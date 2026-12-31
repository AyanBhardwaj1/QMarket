// Pairs scanner: Engle–Granger scan with a multiple-testing correction, then a
// walk-forward Kalman backtest of one pair with PSR, DSR and a bootstrap Sharpe interval.

import { post } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, table, status, callout, stat, asyncPanel, chips,
  selectField, numberField, validateAll, prefs, busy, emptyState,
} from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';
import { metaFor } from './common.js';

export const portfolioAware = true;

export async function mount(page, ctx) {
  const { store } = ctx;
  const saved = prefs.get('qmd.pairs', {});
  let datasetId = store.dataset(saved.dataset) ? saved.dataset : store.activeDatasetId();
  const head = pageHead({
    title: 'Pairs scanner',
    sub: 'Finds assets whose prices are tied together over time, then tests whether trading the gap between them would have paid after costs. Corrections for scanning many pairs are built in.',
    meta: metaFor(ctx, { datasetId }),
  });
  page.appendChild(head);
  if (!datasetId) { page.appendChild(card({ body: [emptyState({ title: 'No datasets', message: 'Import price data first.', action: h('a', { class: 'btn btn-primary', href: '#/data', text: 'Import data' }) })] })); return; }

  const dsF = selectField({ label: 'Dataset', value: datasetId, options: store.datasets.map((d) => ({ value: d.id, label: d.name })), onChange: (v) => { datasetId = v; loadSymbols(); } });
  dsF.el.classList.add('grow');
  const lbF = selectField({ label: 'History tested', value: saved.lookback_days || 756, options: [{ value: 504, label: '2 years' }, { value: 756, label: '3 years' }, { value: 1260, label: '5 years' }, { value: 0, label: 'Full history' }] });
  const maxF = selectField({ label: 'Show top', value: saved.max_results || 20, options: [10, 20, 50].map((v) => ({ value: v, label: `${v} pairs` })) });
  const symHost = h('div', { class: 'mt-16' });
  let symChips = null;
  const scanBtn = button('Scan pairs', { kind: 'primary', type: 'submit' });
  const formErr = h('div');
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const form = h('form', { class: 'card', novalidate: true, 'aria-label': 'Scan settings' },
    h('div', { class: 'controls' }, dsF.el, lbF.el, maxF.el), symHost, formErr, h('div', { class: 'form-actions' }, scanBtn, statusEl));
  async function loadSymbols() {
    const d = store.dataset(datasetId);
    const syms = d ? d.symbols : [];
    const keep = saved.dataset === datasetId && Array.isArray(saved.symbols) ? saved.symbols.filter((s) => syms.includes(s)) : syms;
    symChips = chips({ label: 'Assets to pair up', items: syms.map((s) => ({ value: s, label: s })), selected: keep.length >= 2 ? keep : syms });
    replace(symHost, symChips.el);
    const meta = head.querySelector('.page-meta');
    if (meta) replace(meta, ...metaFor(ctx, { datasetId }));
  }
  loadSymbols();
  let scan = null;
  const btHost = h('div', { class: 'section' });
  const panel = asyncPanel({
    statusEl, loadingText: 'Testing every pair', errorTitle: 'The scan could not be run',
    load: (signal) => post('/api/pairs/scan', reqScan(), { signal }),
    render: (r, el) => { scan = r; renderScan(r, el); },
  });
  function reqScan() { return { dataset: datasetId, symbols: symChips.value(), lookback_days: Number(lbF.value()), max_results: Number(maxF.value()) }; }
  form.addEventListener('submit', (e) => {
    e.preventDefault();
    clear(formErr);
    const rq = reqScan();
    if (rq.symbols.length < 2) { formErr.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'Choose at least two assets'))); return; }
    prefs.set('qmd.pairs', { ...rq, dataset: datasetId });
    busy(scanBtn, () => panel.reload());
  });
  page.append(form, h('div', { class: 'mt-16' }, panel.el), btHost);
  panel.reload();

  let selectedKey = null;
  function renderScan(r, el) {
    const pairs = r.pairs || [];
    const passing = pairs.filter((x) => x.significant_bonferroni).length;
    el.appendChild(callout('info', `${F.int(r.tested)} pairs tested`,
      h('p', null, `If none of these pairs were truly linked, about `, h('strong', { text: F.num(r.expected_false_positives, 1) }), ` would still look significant at the usual 5% level, by luck alone. To keep the chance of even one false discovery near 5%, a pair needs a p-value below `,
        h('strong', { text: F.pval(r.bonferroni_p) }), ` (the Bonferroni threshold, 5% divided by ${F.int(r.tested)}).`),
      h('p', { class: 'mt-8' }, passing ? `${F.plural(passing, 'pair')} ${passing === 1 ? 'passes' : 'pass'} that bar.` : 'No pair passes that bar, so treat every result below as a lead to check, not a finding.')));
    if (!pairs.length) { el.appendChild(emptyState({ title: 'No pairs returned' })); return; }
    if (!selectedKey || !pairs.some((x) => key(x) === selectedKey)) selectedKey = key(pairs[0]);
    const tableHost = h('div');
    el.appendChild(card({ title: 'Ranked by evidence', sub: 'Lower p-values are stronger evidence that the spread between the two prices reverts to a mean. Select a pair to backtest it.', body: [tableHost] }));
    function paint() {
      replace(tableHost, table([
        { key: 'rank', label: '#', num: true, render: (x) => F.int(pairs.indexOf(x) + 1) },
        { key: 'pair', label: 'Pair', render: (x) => h('b', { class: 'nowrap', text: `${x.a} / ${x.b}` }) },
        { key: 'pvalue', label: 'p-value', num: true, format: F.pval },
        { key: 'significant_bonferroni', label: 'After correction', render: (x) => (x.significant_bonferroni ? status('good', 'Passes') : status('neutral', 'Does not pass')) },
        { key: 'eg_stat', label: 'EG statistic', num: true, format: (v) => F.num(v, 2) },
        { key: 'correlation', label: 'Correlation', num: true, format: (v) => F.num(v, 2), title: 'Of daily returns' },
        { key: 'hedge_ratio', label: 'Hedge ratio', num: true, format: (v) => F.num(v, 2), title: 'Dollars of the second asset per dollar of the first, from log prices' },
        { key: 'half_life', label: 'Half-life', num: true, format: (v) => `${F.num(v, 1)} d`, title: 'Days for a gap to halve on average' },
        { key: 'hurst', label: 'Hurst', num: true, format: (v) => F.num(v, 2), title: 'Below 0.5 means mean-reverting' },
      ], pairs, { rowKey: key, selectedKey, onRowClick: (x) => { selectedKey = key(x); paint(); backtest(x); btHost.scrollIntoView({ behavior: 'smooth', block: 'start' }); }, rowLabel: (x) => `Backtest ${x.a} and ${x.b}` }),
      h('p', { class: 'fine mt-12', text: 'Half-life is how long, on average, a gap takes to close halfway. Hurst below 0.5 points to mean reversion; near 0.5 is a random walk.' }));
    }
    paint();
    (r.notes || []).forEach((n) => el.appendChild(h('p', { class: 'fine', text: n })));
    backtest(pairs.find((x) => key(x) === selectedKey));
  }

  const bs = { entry_z: 2, exit_z: 0.5, stop_z: 4, cost_bps: 2, calibration_days: 500, ...prefs.get('qmd.pairs.bt', {}) };
  const entryF = numberField({ label: 'Enter at |z|', value: bs.entry_z, min: 0.1, max: 10 });
  const exitF = numberField({ label: 'Exit at |z|', value: bs.exit_z, min: 0, max: 10 });
  const stopF = numberField({ label: 'Stop at |z|', value: bs.stop_z, min: 0.2, max: 20 });
  const costF = numberField({ label: 'Cost', value: bs.cost_bps, min: 0, max: 100, unit: 'bps' });
  const calF = numberField({ label: 'Calibration window', value: bs.calibration_days, min: 100, max: 2000, integer: true, unit: 'days' });
  let current = null;
  const btStatus = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const btPanel = asyncPanel({
    statusEl: btStatus, loadingText: 'Backtesting the pair', errorTitle: 'The backtest could not be run',
    load: (signal) => post('/api/pairs/backtest', {
      dataset: datasetId, a: current.a, b: current.b, entry_z: entryF.value(), exit_z: exitF.value(), stop_z: stopF.value(),
      cost_bps: costF.value(), calibration_days: calF.value(), n_trials: scan ? scan.tested : 1,
    }, { signal }),
    render: (r, el) => renderBacktest(r, el),
  });
  const btErr = h('div');
  const btBtn = button('Run backtest', { type: 'submit' });
  const btForm = h('form', { novalidate: true },
    h('div', { class: 'form-grid' }, entryF.el, exitF.el, stopF.el, costF.el, calF.el), btErr,
    h('div', { class: 'form-actions' }, btBtn, btStatus));
  btForm.addEventListener('submit', (e) => {
    e.preventDefault();
    if (!current) return;
    clear(btErr);
    if (!validateAll([entryF, exitF, stopF, costF, calF])) return;
    if (!(exitF.value() < entryF.value() && entryF.value() < stopF.value())) {
      btErr.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'Check the bands', h('p', { text: 'The exit level must be below the entry level, and the entry level below the stop.' }))));
      return;
    }
    prefs.set('qmd.pairs.bt', { entry_z: entryF.value(), exit_z: exitF.value(), stop_z: stopF.value(), cost_bps: costF.value(), calibration_days: calF.value() });
    busy(btBtn, () => btPanel.reload());
  });
  const btTitle = h('h2', { class: 'section-title' });
  const btSub = h('p', { class: 'section-sub' });
  btHost.append(h('div', { class: 'section-head' }, h('div', null, btTitle, btSub)),
    card({ title: 'Trading rules', sub: 'The z-score measures how far the spread is from its usual level, in standard deviations. A trade opens beyond the entry band and closes inside the exit band or beyond the stop.', body: [btForm] }),
    h('div', { class: 'mt-16' }, btPanel.el));
  btHost.hidden = true;

  function backtest(pair) {
    if (!pair) return;
    current = pair;
    btHost.hidden = false;
    btTitle.textContent = `Backtest: ${pair.a} against ${pair.b}`;
    btSub.textContent = 'Walk-forward with the latent-spread Kalman model: the model is recalibrated on past data only, and costs are deducted on every trade.';
    btPanel.reload();
  }

  function renderBacktest(r, el) {
    const s = r.stats || {};
    // The server models y against x (the direction that fits better), which
    // may be the reverse of the order the pair was picked in.
    const Y = r.y || current.a, X = r.x || current.b;
    btTitle.textContent = `Backtest: ${Y} against ${X}`;
    const ci = s.sharpe_ci || [];
    const ntr = scan ? scan.tested : 1;
    el.appendChild(h('div', { class: 'stats' },
      stat({ label: 'Sharpe ratio', value: F.num(s.sharpe), sub: ci.length === 2 ? `95% interval ${F.num(ci[0])} to ${F.num(ci[1])}` : null, means: ci.length === 2 && ci[0] <= 0 ? 'The interval includes zero: the edge may not be real.' : 'Stationary-bootstrap interval from resampled returns.' }),
      stat({ label: 'Probabilistic Sharpe', value: F.pct(s.psr, 0), means: 'Chance the true Sharpe is above zero, looking at this pair alone.' }),
      stat({ label: 'Deflated Sharpe', value: F.pct(s.dsr, 0), tone: s.dsr >= 0.95 ? 'good' : null, means: `The same chance after allowing for ${F.int(ntr)} pairs scanned.` }),
      stat({ label: 'Annual return', value: F.signedPct(s.cagr), sub: `Volatility ${F.pct(s.ann_vol)}` }),
      stat({ label: 'Max drawdown', value: F.pct(s.max_drawdown), tone: 'bad', sub: `Sortino ${F.num(s.sortino)}` }),
      stat({ label: 'Trades', value: F.int(s.trades), sub: `Spread half-life ${F.num(r.half_life, 1)} days, φ ${F.num(r.phi, 3)}` })));
    const verdict = s.dsr >= 0.95 ? callout('good', 'Survives the multiple-testing correction', h('p', { text: `Even after allowing for ${F.int(ntr)} pairs tried, there is a ${F.pct(s.dsr, 0)} chance the true Sharpe ratio is positive. Past mean reversion can still break down.` }))
      : callout('warn', 'Could be luck', h('p', { text: `After allowing for ${F.int(ntr)} pairs tried, the chance that the true Sharpe ratio is positive is ${F.pct(s.dsr, 0)}, below the usual 95% bar.` }));
    el.appendChild(h('div', { class: 'grid cols-2' }, verdict,
      callout('info', 'Why the deflated Sharpe ratio', h('p', { text: 'Pick the best of many backtests and its Sharpe ratio will look good even if none has an edge. The deflated Sharpe ratio (Bailey and López de Prado, 2014) raises the bar by the best score expected from that many tries, and also corrects for short samples, skew and fat tails.' }))));
    const eqHost = h('div'), zHost = h('div'), hrHost = h('div'), posHost = h('div');
    el.appendChild(card({ title: 'Growth of 1', sub: 'After costs, traded only after the calibration window.', body: [eqHost, h('div', { class: 'mt-16' }, h('h3', { class: 'field-label', text: 'Position in the spread' }), posHost)] }));
    el.appendChild(h('div', { class: 'grid cols-2' },
      card({ title: 'Spread z-score', sub: 'With the entry, exit and stop bands.', body: [zHost] }),
      card({ title: 'Hedge ratio', sub: `Dollars of ${X} held against each dollar of ${Y}, as the Kalman filter updates it.`, body: [hrHost] })));
    (r.notes || []).forEach((n) => el.appendChild(h('p', { class: 'fine', text: n })));
    const eq = r.equity || {};
    lineChart(eqHost, { xType: 'date', x: eq.dates, series: [{ name: 'Strategy', y: eq.values, cls: 'c-own', fmt: (v) => F.num(v, 3) }], height: 260, yFormat: (v) => F.num(v, 2), tipX: F.date, hlines: [{ y: 1, label: 'Start' }], ariaLabel: 'Pair strategy growth' });
    const z = r.spread_z || {};
    const en = entryF.value(), ex = exitF.value(), sp = stopF.value();
    lineChart(zHost, {
      xType: 'date', x: z.dates, series: [{ name: 'z-score', y: z.values, cls: 'c-s1', thin: true, fmt: (v) => F.num(v, 2) }], height: 260, yFormat: (v) => F.num(v, 1), tipX: F.date,
      hlines: [{ y: en, label: `Entry ±${F.numFlex(en, 2)}` }, { y: -en }, { y: ex, label: `Exit ±${F.numFlex(ex, 2)}` }, { y: -ex }, { y: sp, label: `Stop ±${F.numFlex(sp, 2)}` }, { y: -sp }],
      ariaLabel: 'Spread z-score with trading bands',
    });
    const pos = r.position || {};
    lineChart(posHost, {
      xType: 'date', x: pos.dates, series: [{ name: 'Position', y: pos.values, cls: 'c-s1', step: true, area: true, fmt: (v) => (v > 0 ? `Long ${Y}, short ${X}` : v < 0 ? `Short ${Y}, long ${X}` : 'Flat') }],
      height: 120, yMin: -1, yMax: 1, yTicks: 2, table: false, yFormat: (v) => (v > 0 ? 'Long' : v < 0 ? 'Short' : 'Flat'), tipX: F.date, zeroLine: true, legend: false, ariaLabel: 'Position in the spread over time',
    });
    const hr = r.hedge_ratio || {};
    lineChart(hrHost, { xType: 'date', x: hr.dates, series: [{ name: 'Hedge ratio', y: hr.values, cls: 'c-s1', fmt: (v) => F.num(v, 3) }], height: 260, yFormat: (v) => F.num(v, 2), tipX: F.date, ariaLabel: 'Hedge ratio over time' });
  }
}

const key = (x) => `${x.a}|${x.b}`;
