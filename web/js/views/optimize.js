// Optimiser: compare weighting methods walk-forward, then turn one into trades.

import { post } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, table, callout, means, asyncPanel, checkbox, chips,
  selectField, numberField, rangeField, validateAll, prefs, tag, busy, emptyState,
} from '../ui.js';
import { lineChart, chartEmpty } from '../charts.js';
import * as F from '../fmt.js';
import { COV_METHODS, metaFor, noPortfolio, sectionHead } from './common.js';

export const portfolioAware = true;

const METHODS = [
  { value: 'equal', label: 'Equal weight', hint: 'The same amount in every asset. A hard benchmark to beat.' },
  { value: 'inverse_vol', label: 'Inverse volatility', hint: 'Less in assets that swing more.' },
  { value: 'min_variance', label: 'Minimum variance', hint: 'Lowest predicted volatility; may sell short.' },
  { value: 'min_variance_long_only', label: 'Minimum variance, long only', hint: 'Same, without short positions.' },
  { value: 'risk_parity', label: 'Equal risk contribution', hint: 'Each asset adds the same share of risk.' },
  { value: 'hrp', label: 'Hierarchical risk parity', hint: 'Clusters similar assets, then splits risk between clusters.' },
  { value: 'max_diversification', label: 'Maximum diversification', hint: 'Maximises the ratio of average volatility to portfolio volatility.' },
];
const LABEL = Object.fromEntries(METHODS.map((m) => [m.value, m.label]));

export async function mount(page, ctx) {
  const { store } = ctx;
  const p = store.active();
  page.appendChild(pageHead({
    title: 'Optimiser',
    sub: 'Seven ways to weight a portfolio, each tested walk-forward: weights are set using only past data, held, then re-estimated, with trading costs deducted.',
    meta: metaFor(ctx, { datasetId: p ? p.dataset : store.activeDatasetId(), portfolio: p }),
  }));
  if (!p) { page.appendChild(card({ body: [noPortfolio()] })); return; }
  let ds;
  try { ds = await store.loadDataset(p.dataset, ctx.signal); } catch (e) { ds = null; }
  const allSyms = ds ? ds.assets.map((a) => a.symbol) : (store.dataset(p.dataset) || {}).symbols || [];

  const saved = prefs.get('qmd.opt', {});
  const methodBoxes = METHODS.map((m) => ({ m, cb: checkbox({ label: m.label, hint: m.hint, checked: saved.methods ? saved.methods.includes(m.value) : true }) }));
  const capF = rangeField({ label: 'Largest weight allowed', min: 0.05, max: 1, step: 0.05, value: saved.max_weight ?? 0.4, format: (v) => (v >= 1 ? 'No cap' : F.pct(v, 0)), hint: 'Applies to the long-only methods.' });
  const lbF = selectField({ label: 'Estimation window', value: saved.lookback_days || 504, options: [{ value: 252, label: '1 year' }, { value: 504, label: '2 years' }, { value: 756, label: '3 years' }, { value: 1260, label: '5 years' }] });
  const rbF = selectField({ label: 'Rebalance every', value: saved.rebalance_days || 21, options: [{ value: 5, label: 'Week' }, { value: 21, label: 'Month' }, { value: 63, label: 'Quarter' }, { value: 252, label: 'Year' }] });
  const covF = selectField({ label: 'Covariance estimate', value: saved.cov_method || 'ledoit_wolf', options: COV_METHODS });
  const costF = numberField({ label: 'Trading cost', value: saved.cost_bps ?? 5, min: 0, max: 200, unit: 'bps', hint: '1 bp is 0.01% of the amount traded.' });
  const symChips = chips({ label: 'Assets to include', items: allSyms.map((s) => ({ value: s, label: s })), selected: saved.symbols && saved.symbols.every((s) => allSyms.includes(s)) ? saved.symbols : allSyms });
  const formErr = h('div');
  const runBtn = button('Run comparison', { kind: 'primary', type: 'submit' });
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const form = h('form', { class: 'card', novalidate: true, 'aria-label': 'Optimiser settings' },
    h('div', { class: 'grid cols-2' },
      h('fieldset', { class: 'fieldset' }, h('legend', { text: 'Methods' }), h('div', { class: 'checks' }, methodBoxes.map((x) => x.cb.el))),
      h('div', { class: 'stack' }, h('div', { class: 'form-grid' }, lbF.el, rbF.el, covF.el, costF.el), capF.el)),
    h('div', { class: 'mt-16' }, symChips.el),
    formErr,
    h('div', { class: 'form-actions' }, runBtn, statusEl));

  function request() {
    return {
      dataset: p.dataset, symbols: symChips.value(), lookback_days: Number(lbF.value()), cov_method: covF.value(),
      methods: methodBoxes.filter((x) => x.cb.value()).map((x) => x.m.value), max_weight: capF.value(),
      rebalance_days: Number(rbF.value()), cost_bps: costF.value(), current: { portfolio: p.id },
    };
  }
  let selected = saved.selected || 'hrp';
  const panel = asyncPanel({
    statusEl, loadingText: 'Backtesting each method', errorTitle: 'The comparison could not be run',
    load: (signal) => post('/api/optimize', request(), { signal }),
    render: (r, el) => render(r, el),
  });
  form.addEventListener('submit', (e) => {
    e.preventDefault();
    clear(formErr);
    if (!validateAll([costF])) return;
    const req = request();
    const problems = [];
    if (!req.methods.length) problems.push('Choose at least one method.');
    if (req.symbols.length < 2) problems.push('Include at least two assets.');
    if (req.max_weight * req.symbols.length < 1 - 1e-9) problems.push(`With ${req.symbols.length} assets, a cap of ${F.pct(req.max_weight, 0)} cannot add up to 100%. Raise the cap or add assets.`);
    if (problems.length) { formErr.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'Check the settings', ...problems.map((t) => h('p', { text: t }))))); return; }
    prefs.set('qmd.opt', { ...req, current: undefined, selected });
    busy(runBtn, () => panel.reload());
  });
  page.append(form, h('div', { class: 'mt-16' }, panel.el));
  panel.reload();

  function render(r, el) {
    const ms = r.methods || [];
    if (!ms.length) { el.appendChild(emptyState({ title: 'No results', message: 'The server returned no methods.' })); return; }
    if (!ms.some((m) => m.method === selected)) selected = ms[0].method;
    const best = ms.reduce((a, b) => ((b.backtest && b.backtest.sharpe) > (a.backtest && a.backtest.sharpe) ? b : a), ms[0]);
    const tableHost = h('div'), eqHost = h('div'), multHost = h('div'), tradesHost = h('div');
    el.append(
      h('div', { class: 'section', style: { marginTop: '8px' } }, sectionHead('Results', `Walk-forward backtests up to ${F.date(r.as_of)}. Pick a method to see its weights and the trades to adopt it.`),
        card({ body: [tableHost, h('div', { class: 'mt-12' }, means('PSR is the probability that the true Sharpe ratio is above zero given how long the test ran. Over a few years, Sharpe differences below about 0.3 are usually within noise, so prefer the simpler method when results are close.'))] })),
      h('div', { class: 'section' }, sectionHead('Growth of 1 in the backtest'), card({ body: [eqHost] })),
      h('div', { class: 'section' }, sectionHead('Weights by method', 'Target weights today. The dark tick marks the weight in your current portfolio.'), multHost),
      h('div', { class: 'section' }, tradesHost));
    (r.notes || []).forEach((n) => el.appendChild(h('p', { class: 'fine mt-8', text: n })));

    function paint() {
      replace(tableHost, table([
        { key: 'label', label: 'Method', render: (m) => h('label', { class: 'row', style: { gap: '8px', flexWrap: 'nowrap', cursor: 'pointer' } },
          h('input', { type: 'radio', name: 'opt-pick', checked: m.method === selected, 'aria-label': `Use ${m.label}`, style: { width: '18px', height: '18px', accentColor: 'var(--own)' }, on: { change: () => pick(m.method) } }),
          h('span', { text: m.label || LABEL[m.method] || m.method }), m === best ? tag('Best Sharpe') : null) },
        { key: 'ex_ante_vol', label: 'Predicted vol', num: true, format: (v) => F.pct(v) },
        { key: 'r', label: 'Return', num: true, render: (m) => F.signedPct(m.backtest && m.backtest.ann_return) },
        { key: 'v', label: 'Volatility', num: true, render: (m) => F.pct(m.backtest && m.backtest.ann_vol) },
        { key: 's', label: 'Sharpe', num: true, render: (m) => F.num(m.backtest && m.backtest.sharpe) },
        { key: 'd', label: 'Max drawdown', num: true, render: (m) => F.pct(m.backtest && m.backtest.max_drawdown) },
        { key: 't', label: 'Turnover', num: true, render: (m) => F.pct(m.backtest && m.backtest.turnover, 0), title: 'Share of the portfolio traded per year, one way' },
        { key: 'psr', label: 'PSR', num: true, render: (m) => F.pct(m.backtest && m.backtest.psr, 0) },
      ], ms, { selectedKey: selected, rowKey: (m) => m.method, onRowClick: (m) => pick(m.method), rowLabel: (m) => `Select ${m.label}` }));

      clear(eqHost);
      // Rebased to 1 at the start, whatever unit the curve comes in.
      const rebase = (v) => { const b = v.find((x) => Number.isFinite(x) && x > 0); return b ? v.map((x) => x / b) : v; };
      const series = ms.filter((m) => m.backtest && m.backtest.equity).map((m) => ({
        name: m.label || LABEL[m.method], x: m.backtest.equity.dates, y: rebase(m.backtest.equity.values),
        cls: m.method === selected ? 'c-own' : m.method === 'equal' ? 'c-s1' : 'c-other', thin: m.method !== selected && m.method !== 'equal',
        fmt: (v) => F.num(v, 3),
      }));
      series.sort((a, b) => (a.cls === 'c-own') - (b.cls === 'c-own'));
      if (!series.length) chartEmpty(eqHost, 'The history is too short for a walk-forward backtest.');
      else lineChart(eqHost, { xType: 'date', series, height: 300, yFormat: (v) => F.num(v, 2), tipX: F.date, ariaLabel: 'Backtest growth for each method', hlines: [{ y: 1, label: 'Start' }] });
      eqHost.appendChild(h('p', { class: 'fine mt-8', text: 'Green is the selected method, blue is equal weight for reference, grey are the others.' }));

      const cur = (r.methods.find((m) => m.method === selected) || {}).trades || [];
      const curW = {};
      for (const t of cur) curW[t.symbol] = t.from_weight;
      for (const m of ms) for (const t of m.trades || []) if (curW[t.symbol] === undefined) curW[t.symbol] = t.from_weight;
      const syms = r.symbols || Object.keys(ms[0].weights);
      const maxW = Math.max(0.05, ...ms.flatMap((m) => Object.values(m.weights).map(Math.abs)), ...Object.values(curW).map(Math.abs));
      replace(multHost, h('div', { class: 'multiples' }, ms.map((m) => {
        const box = h('button', { type: 'button', class: ['multiple', m.method === selected && 'selected'], style: { textAlign: 'left', cursor: 'pointer', font: 'inherit', color: 'inherit' }, 'aria-pressed': String(m.method === selected) },
          h('span', { class: 'multiple-head' }, h('span', { text: m.label || LABEL[m.method] }), h('span', { class: 'fine', title: 'Effective number of positions, 1 / sum of squared weights', text: `eff. N ${F.num(m.effective_n, 1)}` })),
          syms.map((s) => {
            const w = m.weights[s] || 0;
            const cw = curW[s];
            return h('div', { class: 'wbar' },
              h('span', { class: 'wbar-sym', text: s }),
              h('span', { class: 'wbar-track', 'aria-hidden': 'true' },
                h('span', { class: 'wbar-fill', style: { width: `${(Math.abs(w) / maxW) * 100}%`, background: w < 0 ? 'var(--bad)' : m.method === selected ? 'var(--own)' : 'var(--s1)' } }),
                typeof cw === 'number' ? h('span', { class: 'wbar-mark', style: { left: `calc(${(Math.abs(cw) / maxW) * 100}% - 1px)` } }) : null),
              h('span', { class: 'wbar-val', text: F.pct(w, 0) }));
          }));
        box.addEventListener('click', () => pick(m.method));
        return box;
      })));

      const m = ms.find((x) => x.method === selected);
      const trades = (m.trades || []).slice().sort((a, b) => Math.abs(b.notional) - Math.abs(a.notional));
      const buys = trades.filter((t) => t.shares > 0).reduce((a, t) => a + Math.abs(t.notional), 0);
      const sells = trades.filter((t) => t.shares < 0).reduce((a, t) => a + Math.abs(t.notional), 0);
      replace(tradesHost, sectionHead(`Trades to adopt ${m.label || LABEL[m.method]}`, `From the ${p.name} at the latest prices.`),
        card({
          body: trades.length ? [
            h('div', { class: 'stats stats-tight' },
              h('div', { class: 'stat stat-plain' }, h('div', { class: 'stat-label', text: 'Buy' }), h('div', { class: 'stat-value small', text: F.money(buys, 0) })),
              h('div', { class: 'stat stat-plain' }, h('div', { class: 'stat-label', text: 'Sell' }), h('div', { class: 'stat-value small', text: F.money(sells, 0) })),
              h('div', { class: 'stat stat-plain' }, h('div', { class: 'stat-label', text: 'Estimated cost' }), h('div', { class: 'stat-value small', text: F.money(m.est_cost) }), h('div', { class: 'stat-means', text: `At ${F.num(costF.value() || 0, 1)} bps of the amount traded.` }))),
            h('div', { class: 'mt-16' }, table([
              { key: 'symbol', label: 'Symbol', render: (t) => h('b', { text: t.symbol }) },
              { key: 'shares', label: 'Action', render: (t) => h('span', { class: t.shares > 0 ? 'tag' : 'tag tag-muted', text: t.shares > 0 ? 'Buy' : 'Sell' }) },
              { key: 'shares_abs', label: 'Shares', num: true, render: (t) => F.int(Math.abs(t.shares)) },
              { key: 'notional', label: 'Amount', num: true, render: (t) => F.money(Math.abs(t.notional), 0) },
              { key: 'w', label: 'Weight now → target', num: true, render: (t) => `${F.pct(t.from_weight)} → ${F.pct(t.to_weight)}` },
            ], trades, { compact: true })),
            h('p', { class: 'fine mt-12', text: 'Share counts are rounded to whole shares, so final weights differ slightly from the targets. Nothing is traded for you: this is a list to act on elsewhere.' }),
          ] : [h('p', { class: 'means', text: 'No trades needed, or the current portfolio has no value to rebalance.' })],
        }));
    }
    function pick(method) {
      selected = method;
      const sv = prefs.get('qmd.opt', {});
      prefs.set('qmd.opt', { ...sv, selected });
      paint();
    }
    paint();
  }
}
