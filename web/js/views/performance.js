// Performance: the time-weighted return of the holdings and the investor's own money-weighted
// return from a transaction ledger, against a benchmark fed the same deposits; the monthly
// calendar, realised gains and open tax lots; the ledger itself (add, delete, CSV import);
// and a rebalancing planner that turns target weights into whole-share trades.

import { post, del, errorMessage } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, icon, table, status, callout, stat, asyncPanel, segmented, selectField,
  numberField, textField, toggleSwitch, validateAll, prefs, toast, busy, confirmDialog, emptyState, errorState, tag, uid,
} from '../ui.js';
import { lineChart, chartEmpty } from '../charts.js';
import * as F from '../fmt.js';
import { metaFor, noPortfolio, sectionHead } from './common.js';

export const portfolioAware = true;

const PREF = 'qmd.performance';
const LIST_ROWS = 12;
const LOT_ROWS = 12;
const MAX_CSV_MB = 8;
const MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
const TYPES = [
  { value: 'buy', label: 'Buy' }, { value: 'sell', label: 'Sell' }, { value: 'deposit', label: 'Deposit' },
  { value: 'withdrawal', label: 'Withdrawal' }, { value: 'dividend', label: 'Dividend' }, { value: 'fee', label: 'Fee' },
];
const TYPE_LABEL = Object.fromEntries(TYPES.map((t) => [t.value, t.label]));
const LOT_METHODS = [
  { value: 'fifo', label: 'FIFO', title: 'First in, first out' },
  { value: 'lifo', label: 'LIFO', title: 'Last in, first out' },
  { value: 'hifo', label: 'HIFO', title: 'Highest cost first: realises the least gain' },
  { value: 'average', label: 'Average', title: 'Average cost of the pool' },
];
const METHOD_NAME = { fifo: 'First in, first out', lifo: 'Last in, first out', hifo: 'Highest cost first', average: 'Average cost' };
const TRADES = new Set(['buy', 'sell']);
const WITH_SYMBOL = new Set(['buy', 'sell', 'dividend']);

export async function mount(page, ctx) {
  const { store } = ctx;
  let p = store.active();
  const head = pageHead({
    title: 'Performance',
    sub: p
      ? `What ${p.name} has returned, measured for the holdings and for your own money, against a benchmark that gets the same deposits; its gains by tax lot; and the trades that bring it back to target.`
      : 'Measure returns from a ledger of transactions.',
    meta: metaFor(ctx, { datasetId: p ? p.dataset : null, portfolio: p }),
  });
  page.appendChild(head);
  if (!p) { page.appendChild(card({ body: [noPortfolio()] })); return; }

  let ds;
  try { ds = await store.loadDataset(p.dataset, ctx.signal); } catch (e) {
    if (ctx.signal.aborted) return;
    page.appendChild(card({ body: [errorState(e, () => ctx.navigate('#/performance'), 'The prices could not be loaded')] }));
    return;
  }
  const cal = ds.dates || [];
  const calSet = new Set(cal);
  const lastIdx = cal.length - 1;
  const prices = ds.prices || {};
  const closeOn = (sym, date) => {
    const arr = prices[sym];
    const i = indexOfDate(cal, date);
    return arr && i >= 0 && typeof arr[i] === 'number' ? arr[i] : null;
  };
  const reloadPage = () => ctx.navigate('#/performance');
  const pid = () => encodeURIComponent(p.id);

  /** Refresh the portfolio after a ledger change; remount when the page has to change shape. */
  async function refresh() {
    await store.refreshPortfolios();
    const np = store.portfolio(p.id);
    if (!np || !(np.transactions || []).length) { reloadPage(); return; }
    p = np;
    ledger.render();
    perf.reload();
    rebalance.reset();
  }

  if (!(p.transactions || []).length) {
    page.appendChild(emptyLedger());
    const reb = rebalanceSection();
    page.appendChild(reb.el);
    return;
  }

  // ---- Controls and the performance report
  const saved = prefs.get(PREF, {});
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const benchOptions = [{ value: 'equal_weight', label: 'Equal weight of all assets' }, ...ds.assets.map((a) => ({ value: a.symbol, label: `${a.symbol} · ${a.name}` }))];
  const benchF = selectField({ label: 'Benchmark', options: benchOptions, value: benchOptions.some((o) => o.value === saved.benchmark) ? saved.benchmark : 'equal_weight', onChange: () => reloadPerf() });
  const lotF = segmented({ label: 'Tax lots', options: LOT_METHODS, value: LOT_METHODS.some((o) => o.value === saved.lot_method) ? saved.lot_method : 'fifo', onChange: () => reloadPerf() });
  function controls() { return { benchmark: benchF.value(), lot_method: lotF.value() }; }
  function reloadPerf() { prefs.set(PREF, controls()); perf.reload(); }
  page.appendChild(h('section', { class: 'card', 'aria-label': 'Performance settings' },
    h('div', { class: 'controls' }, benchF.el, lotF.el, h('div', { style: { flex: 1 } }), statusEl)));

  const perf = asyncPanel({
    statusEl,
    loadingText: 'Replaying the ledger',
    errorTitle: 'Performance could not be measured',
    load: (signal) => post('/api/performance', { portfolio: p.id, ...controls(), max_points: 600 }, { signal }),
    render: (r, el) => {
      renderPerformance(r, el);
      if (scrollToLedger) { scrollToLedger = false; requestAnimationFrame(() => ledger.el.scrollIntoView({ block: 'start' })); }
    },
  });
  let scrollToLedger = !!(ctx.params && ctx.params[0] === 'ledger');
  page.appendChild(h('div', { class: 'mt-16' }, perf.el));

  const ledger = ledgerSection();
  page.appendChild(ledger.el);
  const rebalance = rebalanceSection();
  page.appendChild(rebalance.el);
  ctx.signal.addEventListener('abort', () => perf.abort());
  perf.reload();

  /* ------------------------------------------------------------ performance report */
  function renderPerformance(r, el) {
    const R = r.returns || {};
    const S = r.summary || {};
    const risk = r.risk || {};
    const ann = !!r.annualised;
    const twr = ann ? R.twr_ann : R.twr_total;
    const mwr = ann ? R.mwr_ann : R.mwr_total;
    const btw = ann ? R.benchmark_twr_ann : R.benchmark_twr_total;
    const bmw = ann ? R.benchmark_mwr_ann : R.benchmark_mwr_total;
    const per = ann ? 'a year' : r.period_days > 0 ? `over ${F.plural(r.period_days, 'day')}` : 'on the first day';
    const totalSub = (v) => (ann && typeof v === 'number' ? `${per} · ${F.signedPct(v)} in total` : per);
    const label = (r.benchmark && r.benchmark.label) || 'Benchmark';
    const gainWord = S.gain >= 0 ? 'gain' : 'loss';

    el.appendChild(h('div', { class: 'stats' },
      stat({ label: 'Holdings (time-weighted)', value: F.signedPct(twr), sub: totalSub(R.twr_total),
        means: 'What the investments earned, whatever you added or took out and when. Compare this one with funds and benchmarks.' }),
      stat({ label: 'Your money (money-weighted)', value: typeof mwr === 'number' ? F.signedPct(mwr) : F.NA,
        sub: typeof mwr === 'number' ? totalSub(R.mwr_total) : 'No single rate fits these flows yet',
        means: 'The rate your own deposits earned, counting when each one went in or came out.' }),
      stat({ label: `Benchmark: ${label}`, value: F.signedPct(btw), sub: totalSub(R.benchmark_twr_total),
        means: typeof bmw === 'number'
          ? `Time-weighted. The same deposits and withdrawals, invested in it on the same days, earned ${F.signedPct(bmw)}${ann ? ' a year' : ''} money-weighted.`
          : 'Time-weighted. The same deposits and withdrawals, invested in it on the same days.' }),
      stat({ label: 'Value', value: F.money(S.value), sub: `${F.money(S.net_contributions)} put in · ${gainWord} ${F.money(Math.abs(S.gain))}`,
        means: `Since ${F.date(r.start)}${incomeText(S.dividends, S.fees)}.` }),
      stat({ label: 'Worst fall', value: F.pct(risk.max_drawdown), tone: risk.max_drawdown > 0 ? 'bad' : null,
        sub: risk.peak ? `${F.month(risk.peak)} to ${F.month(risk.trough)}` : 'No fall yet',
        means: risk.peak ? (risk.recovery ? `Back at the peak by ${F.month(risk.recovery)}.` : 'Not yet back at the peak.') : null }),
      stat({ label: 'Volatility', value: F.pct(risk.ann_vol), sub: 'A year, of the daily time-weighted returns' })));

    el.appendChild(h('div', { class: 'grid cols-2 mt-16' },
      card({
        title: 'Two ways to measure a return',
        body: [h('p', { class: 'means', text: 'The time-weighted return chains the daily returns of the holdings, so deposits and withdrawals do not move it: it is the return of the investments. The money-weighted return is the single yearly rate that turns your deposits into what you have now: it rewards adding money before a rise and penalises adding it before a fall.' }),
          h('p', { class: 'means mt-8', text: typeof mwr === 'number' && typeof twr === 'number'
            ? (Math.abs(mwr - twr) < 0.0025 ? 'Here the two are close, so the timing of your deposits made little difference.'
              : mwr > twr ? `Here your own return is ${F.pct(mwr - twr)} ${ann ? 'a year ' : ''}higher, so on balance your money went in before the better stretches.`
                : `Here your own return is ${F.pct(twr - mwr)} ${ann ? 'a year ' : ''}lower, so on balance your money went in before the weaker stretches.`)
            : 'Here no single money-weighted rate balances the money in and out yet, so there is nothing to compare.' }),
          h('p', { class: 'fine mt-8' }, h('a', { href: '#/methods/twr-mwr', text: 'How these are computed' }))],
      }),
      card({ title: 'What the numbers say', body: [h('ul', { class: 'notes' }, (r.notes || []).map((n) => h('li', { text: n })))] })));

    // Value, money in and benchmark
    const sr = r.series || {};
    const chartHost = h('div');
    el.appendChild(h('div', { class: 'section' }, sectionHead('Value over time', `The account against the money put in, and the benchmark account fed the same deposits and withdrawals. Data to ${F.date(r.end)}.`),
      card({ body: [chartHost] })));
    const ser = (s) => s || { dates: [], values: [] };
    if (ser(sr.value).dates.length < 2) chartEmpty(chartHost, 'The chart starts after the ledger\'s second trading day.', 160);
    else lineChart(chartHost, {
      xType: 'date', height: 300,
      series: [
        { name: 'Account value', x: ser(sr.value).dates, y: ser(sr.value).values, cls: 'c-own', area: true, fmt: (v) => F.money(v) },
        { name: `Benchmark: ${label}`, x: ser(sr.benchmark).dates, y: ser(sr.benchmark).values, cls: 'c-s1', dash: true, fmt: (v) => F.money(v) },
        { name: 'Money put in', x: ser(sr.invested).dates, y: ser(sr.invested).values, cls: 'c-other', step: true, fmt: (v) => F.money(v) },
      ],
      yFormat: (v) => F.compact(v), tipX: F.date, includeZero: true, ariaLabel: 'Account value, benchmark account and money put in over time',
    });

    // Calendar
    el.appendChild(h('div', { class: 'section' }, sectionHead('Monthly returns', 'Each month and year by the Modified Dietz method, which weights each deposit by how long it was invested in the period.'),
      card({ body: [calendarTable(r.calendar || [])] })));

    // Gains and lots
    const rz = r.realised || {};
    const un = r.unrealised || {};
    const signedCell = (v) => h('span', { class: v < 0 ? 'neg' : v > 0 ? 'pos' : null, text: F.signedMoney(v) });
    const byYear = table([
      { key: 'year', label: 'Year', render: (y) => h('b', { text: String(y.year) }) },
      { key: 'sales', label: 'Sales', num: true, render: (y) => F.int(y.sales) },
      { key: 'proceeds', label: 'Proceeds', num: true, render: (y) => F.money(y.proceeds) },
      { key: 'cost', label: 'Cost basis', num: true, render: (y) => F.money(y.cost) },
      { key: 'short_term', label: 'Short term', num: true, render: (y) => signedCell(y.short_term) },
      { key: 'long_term', label: 'Long term', num: true, render: (y) => signedCell(y.long_term) },
      { key: 'total', label: 'Total', num: true, render: (y) => h('b', null, signedCell(y.total)) },
    ], rz.by_year || [], { compact: true, empty: 'No sales yet, so nothing has been realised.' });
    const methods = table([
      { key: 'method', label: 'Lot method', cls: 'nowrap', render: (m) => h('span', { text: METHOD_NAME[m.method] || m.method }) },
      { key: 'realised_total', label: 'Realised', num: true, render: (m) => signedCell(m.realised_total) },
      { key: 'long_term', label: 'of which long term', num: true, render: (m) => signedCell(m.long_term) },
      { key: 'unrealised', label: 'Unrealised', num: true, render: (m) => signedCell(m.unrealised) },
    ], r.methods || [], { compact: true, highlight: (m) => m.method === r.lot_method });
    el.appendChild(h('div', { class: 'section' }, sectionHead('Gains and tax lots', 'A sale is long term when its shares were held for more than a year. The lot method decides which shares a sale takes, and so how much gain it realises now and how much is left for later.'),
      h('div', { class: 'stack' },
        card({
          title: 'Realised gains by year',
          sub: `Under ${(METHOD_NAME[r.lot_method] || r.lot_method).toLowerCase()}: ${F.signedMoney(rz.total)} in total, ${F.signedMoney(rz.long_term)} long term.`,
          body: [byYear],
        }),
        card({ title: 'Each lot method on this ledger', sub: 'Realised plus unrealised gain is the same under every method; only the timing changes.', body: [methods] })),
      lotsCard(r.lots || [], un)));
  }

  function calendarTable(years) {
    if (!years.length) return h('p', { class: 'means', text: 'No complete months yet.' });
    const cellStyle = (v, full) => {
      if (typeof v !== 'number') return null;
      const a = Math.min(1, Math.abs(v) / full);
      return { background: `color-mix(in srgb, var(${v >= 0 ? '--good' : '--bad'}) ${Math.round(8 + 32 * a)}%, var(--card))` };
    };
    const sticky = { position: 'sticky', left: 0, zIndex: 1 };
    const head = h('thead', null, h('tr', null, h('th', { scope: 'col', style: sticky, text: 'Year' }), MONTHS.map((m) => h('th', { scope: 'col', class: 'num', text: m })), h('th', { scope: 'col', class: 'num', text: 'Year' })));
    const body = h('tbody', null, years.slice().reverse().map((y) => h('tr', null,
      h('th', { scope: 'row', style: sticky, text: String(y.year) }),
      (y.months || []).map((v, i) => h('td', { class: 'num', style: cellStyle(v, 0.08), title: typeof v === 'number' ? `${MONTHS[i]} ${y.year}: ${F.signedPct(v, 2)}` : null, text: typeof v === 'number' ? F.signedPct(v, 1) : F.NA })),
      h('td', { class: 'num', style: cellStyle(y.year_return, 0.25) }, h('b', { text: typeof y.year_return === 'number' ? F.signedPct(y.year_return, 1) : F.NA })))));
    return h('div', null,
      h('div', { class: 'table-wrap', tabIndex: 0, 'aria-label': 'Monthly returns, scrollable' },
        h('table', { class: 'table table-compact', style: { minWidth: '760px' } },
          h('caption', { class: 'visually-hidden', text: 'Monthly and yearly returns, most recent year first' }), head, body)),
      h('p', { class: 'fine mt-8', text: 'Green cells are gains and red cells losses; the stronger the colour, the larger the move. A dash means no data for that month.' }));
  }

  function lotsCard(lots, un) {
    const host = h('div');
    let all = false;
    const draw = () => {
      const shown = all ? lots : lots.slice(0, LOT_ROWS);
      replace(host, table([
        { key: 'symbol', label: 'Symbol', cls: 'nowrap', render: (l) => h('b', { text: l.symbol }) },
        { key: 'opened', label: 'Bought', cls: 'nowrap', render: (l) => F.date(l.opened) },
        { key: 'shares', label: 'Shares', num: true, render: (l) => F.numFlex(l.shares, 4) },
        { key: 'cost_per_share', label: 'Cost each', num: true, render: (l) => F.price(l.cost_per_share) },
        { key: 'cost_basis', label: 'Cost basis', num: true, render: (l) => F.money(l.cost_basis) },
        { key: 'value', label: 'Value', num: true, render: (l) => F.money(l.value) },
        { key: 'unrealised', label: 'Unrealised', num: true, render: (l) => h('span', { class: l.unrealised < 0 ? 'neg' : 'pos', text: F.signedMoney(l.unrealised) }), sub: (l) => (typeof l.unrealised_pct === 'number' ? F.signedPct(l.unrealised_pct) : '') },
        { key: 'holding_days', label: 'Held', num: true, cls: 'nowrap', render: (l) => heldText(l.holding_days) },
        { key: 'term', label: 'Term', render: (l) => (l.term === 'long' ? tag('Long') : tag('Short', true)) },
      ], shown, { compact: true, empty: 'No open lots: every position has been sold.' }),
      lots.length > LOT_ROWS ? h('div', { class: 'mt-12' }, button(all ? `Show the oldest ${LOT_ROWS}` : `Show all ${F.int(lots.length)} lots`, { onClick: () => { all = !all; draw(); } })) : null);
    };
    draw();
    return h('div', { class: 'mt-16' }, card({
      title: 'Open lots',
      sub: `Oldest first, priced at the last close. Unrealised ${F.signedMoney(un.total)}: ${F.signedMoney(un.long_term)} long term and ${F.signedMoney(un.short_term)} short term.`,
      body: [host],
    }));
  }

  /* ------------------------------------------------------------ the ledger */
  function ledgerSection() {
    const listHost = h('div');
    let all = false;
    const sec = h('section', { class: 'section', id: 'ledger', 'aria-labelledby': 'ledger-h', style: { scrollMarginTop: 'calc(var(--topbar-h) + 16px)' } });
    const head = sectionHead('Ledger', 'Every deposit, purchase, sale, dividend and fee, with its date. Holdings and cash are what replaying it leaves.');
    head.querySelector('.section-title').id = 'ledger-h';
    sec.appendChild(head);

    function render() {
      const txs = (p.transactions || []).slice().reverse();
      const shown = all ? txs : txs.slice(0, LIST_ROWS);
      replace(listHost,
        table([
          { key: 'date', label: 'Date', cls: 'nowrap', render: (t) => F.date(t.date) },
          { key: 'type', label: 'Type', cls: 'nowrap', render: (t) => TYPE_LABEL[t.type] || t.type },
          { key: 'symbol', label: 'Symbol', cls: 'nowrap', render: (t) => t.symbol || F.NA },
          { key: 'shares', label: 'Shares', num: true, render: (t) => (TRADES.has(t.type) ? F.numFlex(t.shares, 4) : F.NA) },
          { key: 'price', label: 'Price', num: true, render: (t) => (TRADES.has(t.type) ? F.price(t.price) : F.NA), sub: (t) => (TRADES.has(t.type) && t.fee ? `fee ${F.money(t.fee)}` : '') },
          { key: 'cash_effect', label: 'Cash', num: true, render: (t) => h('span', { class: t.cash_effect < 0 ? 'neg' : 'pos', text: F.signedMoney(t.cash_effect) }) },
          { key: 'note', label: 'Note', render: (t) => h('span', { style: { display: 'inline-block', minWidth: '10ch' }, text: t.note || '' }) },
          { key: 'del', label: 'Delete', render: (t) => h('button', { class: 'icon-btn', type: 'button', 'aria-label': `Delete ${describe(t)}`, title: 'Delete', on: { click: () => removeTx(t) } }, icon('trash')) },
        ], shown, { compact: true, caption: `${F.plural(txs.length, 'transaction')}, newest first.` }),
        txs.length > LIST_ROWS ? h('div', { class: 'mt-12' }, button(all ? `Show the latest ${LIST_ROWS}` : `Show all ${F.int(txs.length)}`, { onClick: () => { all = !all; render(); } })) : null);
    }

    async function removeTx(t) {
      const ok = await confirmDialog({ title: 'Delete this transaction?', message: `${describe(t)} will be removed from the ledger, and holdings and cash recalculated.`, confirmLabel: 'Delete', danger: true });
      if (!ok) return;
      try {
        await del(`/api/portfolios/${pid()}/transactions/${encodeURIComponent(t.id)}`);
        toast(`Deleted ${describe(t)}.`, 'good');
        await refresh();
      } catch (e) { toast(errorMessage(e), 'bad', 10000); }
    }

    render();
    sec.appendChild(card({ title: 'Transactions', body: [listHost] }));
    sec.appendChild(h('div', { class: 'grid cols-2 mt-16' }, addForm(), importCard(false)));
    return { el: sec, render };
  }

  function addForm() {
    const typeF = selectField({ label: 'Type', options: TYPES, value: 'buy', onChange: sync });
    const dateF = dateField({ label: 'Date', value: cal[lastIdx], cal, calSet, onChange: hintPrice });
    const symF = selectField({ label: 'Symbol', options: ds.assets.map((a) => ({ value: a.symbol, label: `${a.symbol} · ${a.name}` })), onChange: hintPrice });
    const sharesF = numberField({ label: 'Shares', value: null, min: 0, describe: 'the number of shares' });
    const priceF = numberField({ label: 'Price', value: null, min: 0, optional: true, hint: 'Leave empty to use the closing price of that day.' });
    const feeF = numberField({ label: 'Fee', value: 0, min: 0, optional: true });
    const amountF = numberField({ label: 'Amount', value: null, min: 0, describe: 'an amount' });
    const noteF = textField({ label: 'Note', required: false, maxLength: 200, placeholder: 'Optional' });
    const errHost = h('div');
    function sync() {
      const t = typeF.value();
      symF.el.hidden = !WITH_SYMBOL.has(t);
      for (const f of [sharesF, priceF, feeF]) f.el.hidden = !TRADES.has(t);
      amountF.el.hidden = TRADES.has(t);
      hintPrice();
    }
    function hintPrice() {
      const px = closeOn(symF.value(), dateF.value());
      priceF.input.placeholder = px ? `Close ${F.price(px)}` : '';
    }
    /** On or after the last transaction, the current holdings and cash are exact, so refuse the obvious cases here. */
    function precheck(b, shares, price, fee, amount) {
      const txs = p.transactions || [];
      const lastDate = txs.length ? txs[txs.length - 1].date : '';
      if (b.date < lastDate) return null;
      const cash = p.cash || 0;
      if (b.type === 'sell') {
        const held = ((p.holdings || []).find((x) => x.symbol === b.symbol) || {}).shares || 0;
        if (shares > held + 1e-9) return `Only ${F.numFlex(held, 4)} ${b.symbol} ${held === 1 ? 'share is' : 'shares are'} held.`;
      } else if (b.type === 'buy') {
        const px = price ?? closeOn(b.symbol, b.date);
        const cost = px ? shares * px + fee : 0;
        if (cost > cash + 1e-6) return `This costs ${F.money(cost)} but cash is ${F.money(cash)}. Add a deposit first.`;
      } else if ((b.type === 'withdrawal' || b.type === 'fee') && amount > cash + 1e-6) {
        return `Cash is ${F.money(cash)}, less than this.`;
      }
      return null;
    }
    sync();
    const addBtn = button('Add to ledger', { kind: 'primary', type: 'submit', iconName: 'plus' });
    const form = h('form', { novalidate: true, 'aria-labelledby': 'add-tx-h' },
      h('div', { class: 'form-grid two' }, typeF.el, dateF.el, symF.el, sharesF.el, priceF.el, feeF.el, amountF.el, noteF.el),
      errHost,
      h('div', { class: 'form-actions' }, addBtn));
    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      clear(errHost);
      const t = typeF.value();
      const fields = [dateF, ...(TRADES.has(t) ? [sharesF, priceF, feeF] : [amountF])];
      if (!validateAll(fields)) return;
      const positive = TRADES.has(t) ? sharesF : amountF;
      if (!(positive.value() > 0)) { positive.setError(`${positive.label} must be more than zero.`); positive.input.focus(); return; }
      if (TRADES.has(t) && priceF.value() !== null && !(priceF.value() > 0)) { priceF.setError('Price must be more than zero.'); priceF.input.focus(); return; }
      const body = { date: dateF.value(), type: t };
      if (WITH_SYMBOL.has(t)) body.symbol = symF.value();
      const refused = precheck(body, sharesF.value(), priceF.value(), feeF.value() || 0, amountF.value());
      if (refused) { (TRADES.has(t) ? sharesF : amountF).setError(refused); (TRADES.has(t) ? sharesF : amountF).input.focus(); return; }
      if (TRADES.has(t)) {
        body.shares = sharesF.value();
        if (priceF.value() !== null) body.price = priceF.value();
        body.fee = feeF.value() || 0;
      } else body.amount = amountF.value();
      if (noteF.value()) body.note = noteF.value();
      await busy(addBtn, async () => {
        try {
          await post(`/api/portfolios/${pid()}/transactions`, body);
          toast(`Added: ${TYPE_LABEL[t].toLowerCase()} on ${F.date(body.date)}.`, 'good');
          sharesF.set(null); amountF.set(null); priceF.set(null); noteF.set('');
          await refresh();
        } catch (err) {
          errHost.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'Not added', h('p', { text: errorMessage(err) }))));
        }
      });
    });
    return card({ title: 'Add a transaction', sub: 'Dates must be trading days of the dataset; cash may not go below zero at a close.', body: [form] });
  }

  /** CSV import. Without a ledger the file replaces the hand-entered holdings. */
  function importCard(replaceOnly) {
    const id = uid('csv');
    const area = h('textarea', { class: 'textarea', id, rows: 6, spellcheck: false, placeholder: 'date,type,symbol,shares,price,amount\n2024-01-02,deposit,,,,10000\n2024-01-02,buy,TECH-1,20,,' });
    const fileId = uid('file');
    const file = h('input', { type: 'file', id: fileId, accept: '.csv,.txt,text/csv', class: 'visually-hidden' });
    const fileBtn = h('label', { class: 'btn', for: fileId }, icon('upload'), h('span', { text: 'Choose a file' }));
    const fileName = h('span', { class: 'fine' });
    file.addEventListener('change', async () => {
      const f = file.files && file.files[0];
      if (!f) return;
      if (f.size > MAX_CSV_MB * 1024 * 1024) { toast(`The file is larger than ${MAX_CSV_MB} MB.`, 'bad'); return; }
      area.value = await f.text();
      fileName.textContent = f.name;
    });
    file.addEventListener('focus', () => fileBtn.classList.add('focus'));
    file.addEventListener('blur', () => fileBtn.classList.remove('focus'));
    const modeF = replaceOnly ? null : segmented({ label: 'The file', options: [{ value: 'append', label: 'Adds to the ledger' }, { value: 'replace', label: 'Replaces it' }], value: 'append', small: true });
    const report = h('div');
    const go = button('Import', { kind: 'primary', type: 'submit', iconName: 'upload' });
    const form = h('form', { novalidate: true },
      h('div', { class: 'field' }, h('label', { class: 'field-label', for: id, text: 'Transactions as CSV' }), area,
        h('div', { class: 'field-hint', text: 'A header row with date and type, then symbol, shares, price, amount, fee and note as needed. Common broker column names are understood.' })),
      h('div', { class: 'row mt-12' }, file, fileBtn, fileName),
      modeF ? h('div', { class: 'mt-12' }, modeF.el) : null,
      report,
      h('div', { class: 'form-actions' }, go));
    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      clear(report);
      if (!area.value.trim()) { toast('Paste the file or choose one first.', 'warn'); area.focus(); return; }
      const mode = replaceOnly ? 'replace' : modeF.value();
      if (mode === 'replace' && !replaceOnly) {
        const ok = await confirmDialog({ title: 'Replace the ledger?', message: `All ${F.plural((p.transactions || []).length, 'transaction')} will be replaced by the file's.`, confirmLabel: 'Replace', danger: true });
        if (!ok) return;
      }
      await busy(go, async () => {
        try {
          const res = await post(`/api/portfolios/${pid()}/transactions/import`, { csv: area.value, mode });
          const rep = res.report || {};
          toast(`Imported ${F.plural(rep.imported || 0, 'transaction')}.`, 'good');
          for (const w of rep.warnings || []) toast(w, 'warn', 9000);
          area.value = '';
          fileName.textContent = '';
          if (replaceOnly) { await store.refreshPortfolios(); reloadPage(); } else await refresh();
        } catch (err) {
          report.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'Nothing was imported', h('p', { text: errorMessage(err) }))));
        }
      });
    });
    return card({
      title: 'Import a file',
      sub: replaceOnly ? 'The transactions replace the hand-entered holdings with what they leave.' : 'All or nothing: a row that does not fit stops the import and names its line.',
      body: [form],
    });
  }

  /* ------------------------------------------------------------ empty state */
  function emptyLedger() {
    const holdings = (p.holdings || []).filter((x) => x.shares > 0);
    const startIdx = Math.max(0, lastIdx - 756);
    const startF = dateField({ label: 'Start date', value: cal[startIdx], cal, calSet, hint: 'The holdings are bought at the closing prices of this day.' });
    const startBtn = button('Start ledger from current holdings', { kind: 'primary', type: 'submit' });
    const startForm = h('form', { novalidate: true }, h('div', { class: 'form-grid one' }, startF.el), h('div', { class: 'form-actions' }, startBtn));
    startForm.addEventListener('submit', async (e) => {
      e.preventDefault();
      if (!validateAll([startF])) return;
      await busy(startBtn, async () => {
        try {
          await post(`/api/portfolios/${pid()}/ledger/start`, { date: startF.value() });
          await store.refreshPortfolios();
          toast(`Started the ledger of "${p.name}" on ${F.date(startF.value())}.`, 'good');
          reloadPage();
        } catch (err) { toast(errorMessage(err), 'bad', 10000); }
      });
    });
    const exampleBtn = button('Load example ledger', { iconName: 'ledger' });
    exampleBtn.addEventListener('click', () => busy(exampleBtn, async () => {
      try {
        const res = await post('/api/ledger/example', {});
        await store.refreshPortfolios();
        toast(res.created ? 'Added the "Example ledger" portfolio and made it active.' : 'Switched to the "Example ledger" portfolio.', 'good');
        if (store.activeId === res.portfolio.id) reloadPage(); else store.setActive(res.portfolio.id);
      } catch (err) { toast(errorMessage(err), 'bad', 10000); }
    }));
    const hasDemo = !!store.dataset('demo');
    return h('div', { class: 'stack' },
      card({ body: [emptyState({
        title: 'No transaction ledger yet',
        iconName: 'ledger',
        message: `"${p.name}" is a list of share counts: it says what the portfolio holds today, not how it got there. A ledger records each deposit, purchase, sale, dividend and fee with its date. From it the Desk measures the return of the holdings and of your own money, compares both with a benchmark that gets the same deposits, and tracks the cost and gain of every tax lot.`,
      })] }),
      h('div', { class: 'grid cols-2' },
        card({
          title: 'Start from current holdings',
          sub: holdings.length || p.cash > 0
            ? `One deposit of their value plus the cash, then a purchase of each of the ${F.plural(holdings.length, 'holding')} at that day's closes. Later transactions build on it.`
            : 'This portfolio holds nothing yet. Add holdings on the Data page, or import a file below.',
          body: [startForm],
        }),
        hasDemo ? card({
          title: 'Try the example',
          sub: 'Monthly savings into four demo funds from 2018, with a sale, a withdrawal, yearly dividends and fees. It is added as a new portfolio, "Example ledger", and made active.',
          body: [h('div', { class: 'form-actions', style: { marginTop: 0 } }, exampleBtn)],
        }) : null),
      importCard(true));
  }

  /* ------------------------------------------------------------ rebalancing */
  function rebalanceSection() {
    const sec = h('section', { class: 'section', id: 'rebalance', 'aria-labelledby': 'rebalance-h' });
    const head = sectionHead('Rebalance', 'Set target weights. Holdings further than the band from their target are traded back to it, in whole shares, without overdrawing cash.');
    head.querySelector('.section-title').id = 'rebalance-h';
    sec.appendChild(head);
    const resultHost = h('div', { class: 'mt-16', 'aria-live': 'polite' });
    const formHost = h('div');
    sec.append(formHost, resultHost);
    const ledgerOn = (p.transactions || []).length > 0;

    function build() {
      const held = (p.holdings || []).filter((x) => x.shares > 0);
      const last = (sym) => { const a = prices[sym]; return a && typeof a[lastIdx] === 'number' ? a[lastIdx] : null; };
      const values = held.map((x) => x.shares * (last(x.symbol) || 0));
      const total = values.reduce((s, v) => s + v, 0);
      if (!(total > 0) && !(p.cash > 0)) {
        replace(formHost, card({ body: [h('p', { class: 'means', text: 'There is nothing to rebalance yet: the portfolio holds no shares and no cash.' })] }));
        return;
      }
      const rows = [];
      const rowsEl = h('div', { class: 'stack', style: { gap: '8px' } });
      const sumEl = h('p', { class: 'fine', 'aria-live': 'polite' });
      const addSel = selectField({ label: 'Add a symbol', options: [], small: true });
      const addBtn = button('Add', { iconName: 'plus', onClick: () => { const s = addSel.value(); if (s) { addRow(s, 0); refreshAdd(); rows[rows.length - 1].f.input.focus(); } } });
      function addRow(sym, w) {
        const f = numberField({ label: `Target for ${sym}`, value: Math.round(w * 1000) / 1000, percent: true, unit: '%', min: 0, max: 1, describe: `a target for ${sym}`, onInput: updateSum });
        f.el.querySelector('.field-label').classList.add('visually-hidden');
        const px = last(sym);
        const rm = h('button', { class: 'icon-btn', type: 'button', 'aria-label': `Remove ${sym} from the targets` }, icon('trash'));
        const el = h('div', { style: { display: 'grid', gridTemplateColumns: 'minmax(0, 1fr) minmax(0, 8rem) 44px', gap: '8px', alignItems: 'center' } },
          h('div', null, h('b', { text: sym }), h('div', { class: 'fine', text: px ? `${F.price(px)} a share` : 'No price' })), f.el, rm);
        const row = { sym, f, el };
        rm.addEventListener('click', () => { rows.splice(rows.indexOf(row), 1); el.remove(); refreshAdd(); updateSum(); });
        rows.push(row);
        rowsEl.appendChild(el);
        updateSum();
      }
      function refreshAdd() {
        const used = new Set(rows.map((r) => r.sym));
        const opts = ds.assets.filter((a) => !used.has(a.symbol)).map((a) => ({ value: a.symbol, label: `${a.symbol} · ${a.name}` }));
        addSel.setOptions(opts.length ? opts : [{ value: '', label: 'Every symbol is listed', disabled: true }]);
        addBtn.disabled = !opts.length;
      }
      function updateSum() {
        const s = rows.reduce((acc, r) => acc + (Number.isFinite(r.f.value()) ? r.f.value() : 0), 0);
        sumEl.textContent = Math.abs(s - 1) < 5e-4 ? `Targets add up to ${F.pct(s)}.` : `Targets add up to ${F.pct(s)}; they are scaled to 100% when planning.`;
      }
      held.forEach((x, i) => addRow(x.symbol, total > 0 ? values[i] / total : 0));
      refreshAdd();

      const bandF = numberField({ label: 'Band', value: 0.02, percent: true, unit: '%', min: 0, max: 0.5, hint: 'Leave a holding alone while it is this close to target.' });
      const minF = numberField({ label: 'Smallest trade', value: 0, min: 0, hint: 'Skip trades worth less than this.' });
      const cashNow = total + (p.cash || 0) > 0 ? (p.cash || 0) / (total + (p.cash || 0)) : 0;
      const bufF = numberField({ label: 'Cash to keep', value: Math.min(0.95, Math.round(cashNow * 1000) / 1000), percent: true, unit: '%', min: 0, max: 0.95, hint: 'Target cash, as a share of value.' });
      const costF = numberField({ label: 'Trading cost', value: 0, min: 0, max: 1000, unit: 'bp', hint: 'Basis points of each trade.' });
      const wholeF = toggleSwitch({ label: 'Whole shares', checked: true, hint: 'Round to whole shares, never overdrawing cash.' });
      const lotF2 = toggleSwitch({ label: 'Sell the highest-cost lots first', checked: ledgerOn, hint: ledgerOn ? 'Realises the least gain.' : 'Needs a ledger to know the lots.' });
      if (!ledgerOn) lotF2.input.disabled = true;
      const planBtn = button('Plan trades', { kind: 'primary', type: 'submit' });
      const form = h('form', { novalidate: true, 'aria-label': 'Rebalance targets and options' },
        h('div', { class: 'grid cols-2' },
          h('div', null,
            h('h3', { class: 'card-title', text: 'Target weights' }),
            h('p', { class: 'card-sub', text: 'Of the invested part, prefilled from today\'s weights.' }),
            h('div', { class: 'mt-12' }, rowsEl),
            h('div', { class: 'row mt-12', style: { alignItems: 'flex-end' } }, addSel.el, addBtn),
            h('div', { class: 'mt-8' }, sumEl)),
          h('div', null,
            h('h3', { class: 'card-title', text: 'Options' }),
            h('div', { class: 'form-grid two mt-12' }, bandF.el, minF.el, bufF.el, costF.el),
            h('div', { class: 'mt-12' }, wholeF.el, lotF2.el))),
        h('div', { class: 'form-actions' }, planBtn));
      form.addEventListener('submit', async (e) => {
        e.preventDefault();
        if (!validateAll([...rows.map((r) => r.f), bandF, minF, bufF, costF])) return;
        const weights = {};
        for (const r of rows) weights[r.sym] = r.f.value();
        if (!Object.values(weights).some((w) => w > 0)) { toast('Give at least one target above zero.', 'warn'); return; }
        const body = {
          portfolio: p.id, target: { weights }, band: bandF.value(), min_trade: minF.value(), cash_buffer: bufF.value(),
          cost_bps: costF.value(), whole_shares: wholeF.value(), lot_aware: ledgerOn ? lotF2.value() : false,
        };
        if (ledgerOn) body.lot_method = (prefs.get(PREF, {}).lot_method) || 'fifo';
        await busy(planBtn, async () => {
          try {
            const res = await post('/api/rebalance', body);
            replace(resultHost, renderPlan(res));
          } catch (err) {
            replace(resultHost, callout('bad', 'No plan', h('p', { text: errorMessage(err) })));
          }
        });
      });
      replace(formHost, card({ body: [form] }));
    }

    function renderPlan(r) {
      const trades = r.trades || [];
      const gain = r.est_realised_gain;
      const cw = r.cash_weight || {};
      const tiles = h('div', { class: 'stats' },
        stat({ label: 'Trades', value: F.int(trades.length), sub: `${F.money(r.traded_value)} traded` }),
        stat({ label: 'Turnover', value: F.pct(r.turnover), sub: 'Traded value over portfolio value' }),
        stat({ label: 'Estimated cost', value: F.money(r.est_cost) }),
        stat({ label: 'Cash after', value: F.money(r.cash_after), sub: `${F.pct(cw.after)} of value` }),
        stat({ label: 'Largest gap after', value: F.pct(r.max_abs_deviation), sub: `${F.pct(r.max_abs_deviation_before)} before` }),
        stat({ label: 'Realised gain', value: typeof gain === 'number' ? F.signedMoney(gain) : F.NA, sub: typeof gain === 'number' ? 'Estimated, from the lots sold' : 'Unknown without a ledger' }));
      const tradeTable = table([
        { key: 'side', label: 'Trade', render: (t) => h('span', { class: `status status-${t.side === 'buy' ? 'good' : 'neutral'}` }, icon(t.side === 'buy' ? 'plus' : 'minus'), t.side === 'buy' ? 'Buy' : 'Sell') },
        { key: 'symbol', label: 'Symbol', cls: 'nowrap', render: (t) => h('b', { text: t.symbol }) },
        { key: 'shares', label: 'Shares', num: true, render: (t) => F.numFlex(t.shares, 4) },
        { key: 'price', label: 'Price', num: true, render: (t) => F.price(t.price) },
        { key: 'value', label: 'Value', num: true, render: (t) => F.money(t.value) },
        { key: 'est_realised_gain', label: 'Est. gain', num: true, render: (t) => (t.side === 'sell' && typeof t.est_realised_gain === 'number' ? h('span', { class: t.est_realised_gain < 0 ? 'neg' : 'pos', text: F.signedMoney(t.est_realised_gain) }) : F.NA) },
      ], trades, { compact: true, empty: 'No trades: every holding is within its band.' });
      const wTable = table([
        { key: 'symbol', label: 'Symbol', cls: 'nowrap', render: (w) => h('b', { text: w.symbol }) },
        { key: 'target', label: 'Target', num: true, render: (w) => F.pct(w.target) },
        { key: 'before', label: 'Before', num: true, render: (w) => F.pct(w.before) },
        { key: 'after', label: 'After', num: true, render: (w) => F.pct(w.after) },
        { key: 'shares_after', label: 'Shares after', num: true, render: (w) => F.numFlex(w.shares_after, 4) },
        { key: 'band', label: 'Band', render: (w) => (w.outside_after ? status('warn', 'Outside') : status('good', 'Inside')) },
      ], [...(r.weights || []), {
        symbol: 'Cash', target: cw.target, before: cw.before, after: cw.after, shares_after: null, cash: true,
        outside_after: Math.abs(cw.after - cw.target) > ((r.options || {}).band ?? 0) + 1e-9,
      }],
      { compact: true, highlight: (w) => !!w.outside_before && !w.cash });
      return h('div', { class: 'stack' }, tiles,
        h('div', { class: 'grid cols-2' },
          card({ title: 'Trades', sub: `At the closes of ${F.date(r.as_of)}.`, body: [tradeTable] }),
          card({ title: 'Weights before and after', sub: 'Highlighted rows were outside their band before.', body: [wTable] })),
        (r.notes || []).length ? card({ title: 'Notes', body: [h('ul', { class: 'notes' }, r.notes.map((n) => h('li', { text: n })))] }) : null);
    }

    build();
    return {
      el: sec,
      reset() { build(); replace(resultHost, h('p', { class: 'fine', text: 'The holdings changed, so plan the trades again.' })); },
    };
  }
}

/* ------------------------------------------------------------ helpers */

function describe(t) {
  const what = TYPE_LABEL[t.type] || t.type;
  if (TRADES.has(t.type)) return `${what} ${F.numFlex(t.shares, 4)} ${t.symbol} on ${F.date(t.date)}`;
  if (t.type === 'dividend') return `${what} of ${F.money(t.amount)} on ${t.symbol}, ${F.date(t.date)}`;
  return `${what} of ${F.money(t.amount)} on ${F.date(t.date)}`;
}

function incomeText(dividends, fees) {
  const parts = [];
  if (dividends > 0) parts.push(`${F.money(dividends)} of dividends`);
  if (fees > 0) parts.push(`${F.money(fees)} of fees`);
  return parts.length ? `, with ${parts.join(' and ')}` : '';
}

function heldText(days) {
  if (typeof days !== 'number') return F.NA;
  if (days < 60) return F.plural(days, 'day');
  if (days < 730) return `${F.int(days / 30.44)} months`;
  return `${F.num(days / 365.25, 1)} years`;
}

/** Index of an ISO date in a sorted calendar, -1 when absent. */
function indexOfDate(cal, date) {
  let lo = 0, hi = cal.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    if (cal[mid] === date) return mid;
    if (cal[mid] < date) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

/** First calendar date on or after `date`, or null. */
function nextTradingDay(cal, date) {
  let lo = 0, hi = cal.length;
  while (lo < hi) { const mid = (lo + hi) >> 1; if (cal[mid] < date) lo = mid + 1; else hi = mid; }
  return lo < cal.length ? cal[lo] : null;
}

/** A date input limited to the dataset calendar; a non-trading day moves to the next one. */
function dateField({ label, value, cal, calSet, hint, onChange }) {
  const id = uid('date');
  const input = h('input', { class: 'input', id, type: 'date', min: cal[0], max: cal[cal.length - 1], autocomplete: 'off' });
  input.value = value || '';
  const hintEl = h('div', { class: 'field-hint', id: id + '-hint', text: hint || `A trading day from ${F.date(cal[0])} to ${F.date(cal[cal.length - 1])}.` });
  const err = h('div', { class: 'field-error', id: id + '-err' }, icon('alert'), h('span'));
  const el = h('div', { class: 'field' }, h('label', { class: 'field-label', for: id, text: label }), input, hintEl, err);
  input.setAttribute('aria-describedby', hintEl.id);
  const baseHint = hintEl.textContent;
  const f = { el, input, label };
  f.setError = (msg) => {
    el.classList.toggle('invalid', !!msg);
    err.lastChild.textContent = msg || '';
    if (msg) input.setAttribute('aria-invalid', 'true'); else input.removeAttribute('aria-invalid');
    input.setAttribute('aria-describedby', [hintEl.id, msg ? err.id : null].filter(Boolean).join(' '));
  };
  f.value = () => input.value;
  f.set = (v) => { input.value = v || ''; };
  f.validate = () => {
    const v = input.value;
    let msg = null;
    if (!v) msg = `Enter ${label.toLowerCase()}.`;
    else if (v < cal[0] || v > cal[cal.length - 1]) msg = `Pick a date from ${F.date(cal[0])} to ${F.date(cal[cal.length - 1])}.`;
    else if (!calSet.has(v)) msg = `${F.date(v)} is not a trading day.`;
    f.setError(msg);
    return msg;
  };
  input.addEventListener('change', () => {
    const v = input.value;
    hintEl.textContent = baseHint;
    if (v && v >= cal[0] && v <= cal[cal.length - 1] && !calSet.has(v)) {
      const n = nextTradingDay(cal, v);
      if (n) { input.value = n; hintEl.textContent = `${F.date(v)} is not a trading day, so the next one, ${F.date(n)}, is used.`; }
    }
    if (el.classList.contains('invalid') || input.value) f.validate();
    if (onChange) onChange(input.value);
  });
  return f;
}
