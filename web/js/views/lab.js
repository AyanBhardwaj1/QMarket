// Strategy lab: backtests one systematic rule over a grid of settings, then asks how much of the
// best result is luck: the probability of backtest overfitting by combinatorially symmetric
// cross-validation, the deflated Sharpe ratio of the best setting, and a buy-and-hold benchmark.

import { get, post } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, table, callout, stat, asyncPanel, chips,
  selectField, numberField, textField, prefs, busy, emptyState, errorState, loadingState,
} from '../ui.js';
import { lineChart, histogram, gridHeatmap } from '../charts.js';
import * as F from '../fmt.js';
import { metaFor, sectionHead } from './common.js';

const PREF = 'qmd.lab';
const BLOCKS = [8, 10, 12, 14, 16, 18, 20];
const PERIODS = [{ value: 0, label: 'Full history' }, { value: 1260, label: 'Last 5 years' }, { value: 756, label: 'Last 3 years' }];
const TABLE_ROWS = 20;

const binom = (n, k) => { let c = 1; for (let i = 0; i < k; i++) c = (c * (n - i)) / (i + 1); return Math.round(c); };
const round6 = (x) => Math.round(x * 1e6) / 1e6;
const finite = (v) => typeof v === 'number' && Number.isFinite(v);

/** A parameter value as text in the grid editor: fractions are typed in percent. */
const editValue = (p, v) => String(p.unit === 'fraction' ? round6(v * 100) : v);

/** A parameter value in prose and tables. */
function paramText(p, v) {
  if (p.type === 'boolean') return v ? 'Long-short' : 'Long only';
  if (p.unit === 'fraction') return F.pct(v, Math.abs(v * 100 - Math.round(v * 100)) > 1e-9 ? 1 : 0);
  if (p.unit === 'days') return `${F.numFlex(v, 1)} ${v === 1 ? 'day' : 'days'}`;
  if (p.unit === 'multiple') return `${F.numFlex(v, 2)}×`;
  return F.numFlex(v, 3);
}
/** Short form for axis ticks. */
function paramTick(p, v) {
  if (p.type === 'boolean') return v ? 'Long-short' : 'Long only';
  if (p.unit === 'days') return F.numFlex(v, 1);
  return paramText(p, v);
}
function unitHint(p) {
  if (p.unit === 'days') return `Days, ${F.numFlex(p.min, 2)} to ${F.numFlex(p.max, 2)}`;
  if (p.unit === 'fraction') return `Percent, ${F.numFlex(p.min * 100, 2)} to ${F.numFlex(p.max * 100, 2)}`;
  if (p.unit === 'multiple') return `Multiple, ${F.numFlex(p.min, 2)} to ${F.numFlex(p.max, 2)}`;
  return `${F.numFlex(p.min, 2)} to ${F.numFlex(p.max, 2)}`;
}
const axisTitle = (p) => (p.unit === 'days' ? `${p.label} (days)` : p.label);

export async function mount(page, ctx) {
  const { store } = ctx;
  const saved = prefs.get(PREF, {});
  let datasetId = store.dataset(saved.dataset) ? saved.dataset : store.activeDatasetId();
  const head = pageHead({
    title: 'Strategy lab',
    sub: 'Backtests a trading rule over a grid of settings, then checks how much of the best result is luck: how often the setting that looked best on one half of the history fell behind on the other half.',
    meta: metaFor(ctx, { datasetId }),
  });
  page.appendChild(head);
  if (!datasetId) {
    page.appendChild(card({ body: [emptyState({ title: 'No datasets', message: 'Import price data first.', action: h('a', { class: 'btn btn-primary', href: '#/data', text: 'Import data' }) })] }));
    return;
  }
  const holder = h('div', null, loadingState('Loading the rules'));
  page.appendChild(holder);
  let catalog;
  try {
    catalog = await get('/api/lab/rules', { signal: ctx.signal });
  } catch (e) {
    if (ctx.signal.aborted) return;
    replace(holder, errorState(e, () => ctx.navigate('#/lab'), 'The rules could not be loaded'));
    return;
  }
  clear(holder);
  const RULES = catalog.rules;
  const LIMITS = catalog.limits;
  let rule = RULES.find((r) => r.rule === saved.rule) || RULES.find((r) => r.rule === 'ma_crossover') || RULES[0];
  const grids = { ...(saved.grids || {}) };

  // ---- Settings form -------------------------------------------------------------------------
  const dsF = selectField({ label: 'Dataset', value: datasetId, options: store.datasets.map((d) => ({ value: d.id, label: d.name })), onChange: (v) => { datasetId = v; loadDataset(); } });
  const ruleF = selectField({ label: 'Rule', value: rule.rule, options: RULES.map((r) => ({ value: r.rule, label: r.label })), onChange: (v) => { saveGrid(); rule = RULES.find((r) => r.rule === v); buildRule(); } });
  const periodF = selectField({ label: 'Test period', value: saved.lookback_days ?? 0, options: PERIODS });
  const costF = numberField({ label: 'Trading cost', value: saved.cost_bps ?? 5, min: 0, max: 1000, unit: 'bps', hint: 'Per unit traded' });
  const blocksF = selectField({ label: 'Cross-validation blocks', value: saved.cscv_blocks || LIMITS.default_blocks, options: BLOCKS.map((b) => ({ value: b, label: `${b} blocks, ${F.int(binom(b, b / 2))} splits` })) });
  const ruleInfo = h('p', { class: 'fine mt-12' });
  const baseHost = h('div', { class: 'mt-16' });
  const symHost = h('div', { class: 'mt-16' });
  const gridHost = h('div', { class: 'form-grid' });
  const countEl = h('p', { class: 'fine mt-8', 'aria-live': 'polite' });
  const formErr = h('div');
  const runBtn = button('Run backtests', { kind: 'primary', type: 'submit' });
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const form = h('form', { class: 'card', novalidate: true, 'aria-label': 'Strategy lab settings' },
    h('div', { class: 'controls' }, dsF.el, ruleF.el, periodF.el, costF.el, blocksF.el), ruleInfo, baseHost, symHost,
    h('div', { class: 'mt-16' }, h('h2', { class: 'field-label', text: 'Settings to try' }),
      h('p', { class: 'fine', text: `Every combination of the values below is backtested, up to ${F.int(LIMITS.max_configs)} combinations. Separate values with commas.` }),
      gridHost, countEl),
    formErr, h('div', { class: 'form-actions' }, runBtn, statusEl));

  let symChips = null, baseF = null, paramFields = [];

  function loadDataset() {
    const d = store.dataset(datasetId);
    const syms = d ? d.symbols : [];
    const keep = saved.dataset === datasetId && Array.isArray(saved.symbols) ? saved.symbols.filter((s) => syms.includes(s)) : syms;
    symChips = chips({ label: 'Assets', items: syms.map((s) => ({ value: s, label: s })), selected: keep.length ? keep : syms });
    replace(symHost, symChips.el);
    const meta = head.querySelector('.page-meta');
    if (meta) replace(meta, ...metaFor(ctx, { datasetId }));
    buildBase();
  }

  function buildBase() {
    if (rule.uses_base) {
      const own = store.portfolios.filter((p) => p.dataset === datasetId);
      const keep = own.some((p) => p.id === saved.base) ? saved.base : '';
      baseF = selectField({
        label: 'Portfolio to scale', value: keep, wide: true,
        options: [{ value: '', label: 'Equal weights of the assets below' }, ...own.map((p) => ({ value: p.id, label: p.name }))],
        onChange: () => { symHost.hidden = !!baseF.value(); },
      });
      replace(baseHost, h('div', { class: 'controls' }, baseF.el));
      symHost.hidden = !!baseF.value();
    } else {
      baseF = null;
      clear(baseHost);
      symHost.hidden = false;
    }
  }

  function gridFor(r) {
    const g = grids[r.rule] || {};
    const out = {};
    for (const p of r.params) out[p.key] = Array.isArray(g[p.key]) && g[p.key].length ? g[p.key] : p.preset;
    return out;
  }

  function buildRule() {
    replace(ruleInfo, h('b', { text: `${rule.label}. ` }), rule.summary, ` After ${rule.source}.`);
    const g = gridFor(rule);
    paramFields = rule.params.map((p) => {
      if (p.type === 'boolean') {
        const c = chips({ label: p.label, items: [{ value: 'false', label: 'Long only' }, { value: 'true', label: 'Long-short' }], selected: g[p.key].map(String), onChange: updateCount });
        return { p, el: c.el, read: () => { const v = c.value().map((s) => s === 'true'); return v.length ? { values: v } : { error: `Choose at least one of long only and long-short.` }; }, setError: () => {} };
      }
      const f = textField({ label: p.label, value: g[p.key].map((v) => editValue(p, v)).join(', '), hint: unitHint(p), maxLength: 600, onInput: updateCount });
      f.input.setAttribute('inputmode', 'decimal');
      f.input.title = p.help;
      const read = () => {
        const parts = f.value().split(/[\s,;]+/).filter(Boolean);
        if (!parts.length) return { error: `Enter at least one value for ${p.label.toLowerCase()}.` };
        const values = [];
        for (const s of parts) {
          let v = Number(s);
          if (!Number.isFinite(v)) return { error: `“${s}” is not a number.` };
          if (p.unit === 'fraction') v = round6(v / 100);
          if (p.type === 'integer' && !Number.isInteger(v)) return { error: `${p.label} takes whole numbers of days.` };
          if (v < p.min - 1e-12 || v > p.max + 1e-12) return { error: `${p.label} must be between ${unitHint(p).replace(/^[A-Za-z]+, /, '')}.` };
          if (values.includes(v)) return { error: `${s} is listed twice.` };
          values.push(v);
        }
        return { values };
      };
      return { p, el: f.el, read, setError: (m) => f.setError(m) };
    });
    replace(gridHost, ...paramFields.map((x) => x.el));
    buildBase();
    updateCount();
  }

  /** Reads the grid; returns {grid, count, valid, error}. */
  function readGrid(showErrors) {
    const grid = {};
    let error = null;
    for (const x of paramFields) {
      const r = x.read();
      if (r.error) { if (!error) error = r.error; if (showErrors) x.setError(r.error); continue; }
      x.setError(null);
      grid[x.p.key] = r.values;
    }
    if (error) return { error };
    let count = 1;
    for (const p of rule.params) count *= grid[p.key].length;
    let valid = count;
    if (rule.rule === 'ma_crossover') valid = grid.fast.reduce((n, f) => n + grid.slow.filter((s) => f < s).length, 0);
    return { grid, count, valid };
  }

  function updateCount() {
    const g = readGrid(false);
    if (g.error) { countEl.textContent = 'Fix the values above to see how many combinations they make.'; return; }
    const blocks = Number(blocksF.value());
    let text = `${F.plural(g.valid, 'combination')} to backtest`;
    if (g.valid < g.count) text += ` (${F.int(g.count - g.valid)} skipped: the fast window must be shorter than the slow one)`;
    if (g.count > LIMITS.max_configs) text = `${F.int(g.count)} combinations: at most ${F.int(LIMITS.max_configs)} can be run at once. Remove some values.`;
    else if (g.valid >= 2) text += `, each scored on ${F.int(binom(blocks, blocks / 2))} splits.`;
    else text += '. With one combination the overfitting test cannot run.';
    countEl.textContent = text;
  }
  blocksF.input.addEventListener('change', updateCount);

  function saveGrid() {
    const g = readGrid(false);
    if (!g.error) grids[rule.rule] = g.grid;
  }

  loadDataset();
  buildRule();

  // ---- Results ---------------------------------------------------------------------------------
  let lastReq = null;
  const panel = asyncPanel({
    statusEl, loadingText: 'Backtesting every combination', errorTitle: 'The backtests could not be run',
    load: (signal) => post('/api/lab/run', lastReq, { signal }),
    render: (r, el) => render(r, el),
  });

  function request() {
    const g = readGrid(true);
    if (g.error) return { error: g.error };
    if (g.count > LIMITS.max_configs) return { error: `The settings make ${F.int(g.count)} combinations; at most ${F.int(LIMITS.max_configs)} can be run at once.` };
    if (g.valid < 1) return { error: 'No combination can run: the fast window must be shorter than the slow window.' };
    if (costF.validate()) return { error: null };
    const rq = { dataset: datasetId, rule: rule.rule, grid: g.grid, cost_bps: costF.value(), lookback_days: Number(periodF.value()), cscv_blocks: Number(blocksF.value()) };
    const base = baseF ? baseF.value() : '';
    if (base) rq.base = { portfolio: base };
    else {
      rq.symbols = symChips.value();
      if (!rq.symbols.length) return { error: 'Choose at least one asset.' };
      if (rq.symbols.length < rule.min_symbols) return { error: `${rule.label} ranks assets against each other: choose at least ${rule.min_symbols}.` };
    }
    return { rq };
  }

  form.addEventListener('submit', (e) => {
    e.preventDefault();
    clear(formErr);
    const { rq, error } = request();
    if (!rq) {
      if (error) formErr.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'Check the settings', h('p', { text: error }))));
      return;
    }
    lastReq = rq;
    saveGrid();
    prefs.set(PREF, { dataset: datasetId, rule: rule.rule, symbols: rq.symbols || saved.symbols, cost_bps: rq.cost_bps, lookback_days: rq.lookback_days, cscv_blocks: rq.cscv_blocks, base: rq.base ? rq.base.portfolio : '', grids });
    Object.assign(saved, prefs.get(PREF, {}));
    busy(runBtn, () => panel.reload());
  });
  page.append(form, h('div', { class: 'section' }, panel.el));
  const first = request();
  if (first.rq) { lastReq = first.rq; panel.reload(); }

  function render(r, el) {
    const R = RULES.find((x) => x.rule === r.rule) || rule;
    const P = Object.fromEntries(R.params.map((p) => [p.key, p]));
    const varying = R.params.filter((p) => (r.grid[p.key] || []).length > 1);
    const describe = (params) => (varying.length ? varying : R.params)
      .map((p) => (p.type === 'boolean' ? paramText(p, params[p.key]).toLowerCase() : `${p.label.toLowerCase()} ${paramText(p, params[p.key])}`)).join(', ');
    const pbo = r.pbo;
    const best = r.best, med = r.median, bench = r.benchmark;
    const bs = best.stats, ms = med.stats, xs = bench.stats;
    const N = r.n_configs;
    const years = r.days / 252;

    el.appendChild(sectionHead(`${R.label}: ${F.plural(N, 'combination')}`,
      `${F.int(r.days)} trading days, ${F.date(r.start)} to ${F.date(r.end)}, on ${F.plural(r.symbols.length, 'asset')}. Costs of ${F.numFlex(r.cost_bps, 2)} bps on every trade.`));

    // Verdict
    const dsrText = N >= 2
      ? `After allowing for the ${F.int(N)} combinations tried, the chance that the best one's true Sharpe ratio is above zero is ${F.pct(bs.dsr, 0)}, ${bs.dsr >= 0.95 ? 'above' : 'below'} the usual 95% bar.`
      : `The chance that its true Sharpe ratio is above zero is ${F.pct(bs.dsr, 0)}.`;
    if (pbo) {
      const v = pbo.verdict;
      const top = (pbo.top_winners || [])[0];
      const topCfg = top ? r.configs[top.id] : null;
      el.appendChild(callout(v.level === 'bad' ? 'bad' : v.level === 'warn' ? 'warn' : 'good', v.title,
        h('p', { text: v.text }), h('p', { class: 'mt-8', text: dsrText }),
        topCfg ? h('p', { class: 'mt-8', text: `Most often best in-sample: ${describe(topCfg.params)}, in ${F.pct(top.share, 0)} of splits.` }) : null));
    } else {
      el.appendChild(callout('info', 'One combination: no overfitting test', h('p', { text: 'The test compares combinations with each other, so it needs at least two. Give more than one value for a setting.' }), h('p', { class: 'mt-8', text: dsrText })));
    }

    // Headline numbers
    const ci = bs.sharpe_ci || [];
    el.appendChild(h('div', { class: 'stats stats-tight mt-16' },
      pbo ? stat({ label: 'Probability of overfitting', value: F.pct(pbo.value, 0), tone: pbo.value >= 0.5 ? 'bad' : pbo.value < 0.2 ? 'good' : null, sub: `${F.int(pbo.n_splits)} splits of ${pbo.blocks} blocks`, means: 'Share of splits in which the in-sample best ended at or below the median out of sample.' }) : null,
      stat({ label: N >= 2 ? 'Best Sharpe ratio' : 'Sharpe ratio', value: F.num(bs.sharpe), sub: ci.length === 2 ? `95% interval ${F.num(ci[0])} to ${F.num(ci[1])}` : null, means: N >= 2 ? describe(best.params) : 'Annualised, after costs.' }),
      N >= 2 ? stat({ label: 'Deflated Sharpe', value: F.pct(bs.dsr, 0), tone: bs.dsr >= 0.95 ? 'good' : null, means: `Chance the best one's true Sharpe ratio is above zero, after ${F.int(N)} tries.` }) : null,
      N >= 2 ? stat({ label: 'Median combination', value: F.num(ms.sharpe), sub: 'Sharpe ratio', means: describe(med.params) }) : null,
      stat({ label: 'Buy and hold', value: F.num(xs.sharpe), sub: 'Sharpe ratio', means: `Equal amounts of the ${F.plural(r.symbols.length, 'asset')}, bought on the first day.` }),
      pbo ? stat({ label: 'Out-of-sample losses', value: F.pct(pbo.prob_oos_loss, 0), means: 'Share of splits in which the in-sample best lost money out of sample.' }) : null));

    // Growth of 1
    const eqHost = h('div');
    el.appendChild(card({ title: 'Growth of 1', sub: 'After costs. Every combination starts from cash on the same day.', body: [eqHost], cls: 'mt-16' }));
    const series = [
      { name: N >= 2 ? 'Best combination' : 'Rule', x: best.equity.dates, y: best.equity.values, cls: 'c-own', fmt: (v) => F.num(v, 3) },
    ];
    if (N >= 2) series.push({ name: 'Median combination', x: med.equity.dates, y: med.equity.values, cls: 'c-s1', fmt: (v) => F.num(v, 3) });
    series.push({ name: 'Buy and hold', x: bench.equity.dates, y: bench.equity.values, cls: 'c-other', dash: true, fmt: (v) => F.num(v, 3) });
    if (r.base) series.push({ name: 'Base, unscaled', x: r.base.equity.dates, y: r.base.equity.values, cls: 'c-s2', dash: true, fmt: (v) => F.num(v, 3) });
    lineChart(eqHost, { xType: 'date', series, height: 300, yFormat: (v) => F.num(v, 2), tipX: F.date, hlines: [{ y: 1, label: 'Start' }], ariaLabel: 'Growth of 1 for the best and median combinations and buy and hold' });

    if (pbo) {
      // Rank distribution and degradation
      const histHost = h('div'), scatHost = h('div');
      const d = pbo.degradation || {};
      const slopeText = finite(d.slope)
        ? (d.slope < 0
          ? `Slope ${F.num(d.slope)}: each extra 1.0 of in-sample Sharpe ratio went with ${F.num(-d.slope)} less out of sample.`
          : `Slope ${F.num(d.slope)}: each extra 1.0 of in-sample Sharpe ratio went with ${F.num(d.slope)} more out of sample.`)
        : 'The in-sample best scored the same in every split, so there is no line to fit.';
      el.appendChild(h('div', { class: 'grid cols-2 mt-16' },
        card({ title: 'Out-of-sample rank of the in-sample best', sub: 'Each split picks the combination with the best Sharpe ratio on half of the blocks and ranks it among all combinations on the other half. Bars left of the median line are splits in which it did no better than a typical combination.', body: [histHost, h('p', { class: 'fine mt-8', text: 'Horizontal axis: the out-of-sample percentile of the in-sample best; 50% is the median combination.' })] }),
        card({ title: 'In-sample against out-of-sample Sharpe ratio', sub: `The in-sample best of each split. ${slopeText}`, body: [scatHost, pbo.points.is.length < pbo.n_splits ? h('p', { class: 'fine mt-8', text: `${F.int(pbo.points.is.length)} of ${F.int(pbo.n_splits)} splits shown, evenly sampled.` }) : null] })));
      const hist = pbo.lambda_histogram;
      const pctl = (l) => 1 / (1 + Math.exp(-l));
      histogram(histHost, {
        edges: hist.edges, counts: hist.counts, height: 240, unit: 'Share of splits',
        xFormat: (l) => F.pct(pctl(l), 0),
        barCls: (lo, hi) => (hi <= 1e-9 ? 'c-bad' : 'c-good'),
        markers: [{ x: 0, label: 'Median', solid: true }],
        ariaLabel: `Out-of-sample rank of the in-sample best: ${F.pct(pbo.value, 0)} of splits at or below the median`,
      });
      const isv = pbo.points.is, oos = pbo.points.oos;
      const data = isv.map((x, i) => ({ x, y: oos[i], tip: [`In-sample ${F.num(x)}`, `Out of sample ${F.num(oos[i])}`] }));
      const fx = isv.filter(finite);
      const lineSeries = [];
      if (finite(d.slope) && fx.length) {
        const lo = Math.min(...fx), hi = Math.max(...fx);
        lineSeries.push({ name: 'Fitted line', x: [lo, hi], y: [d.intercept + d.slope * lo, d.intercept + d.slope * hi], cls: 'c-s2', fmt: (v) => F.num(v, 2) });
      }
      lineChart(scatHost, {
        xType: 'number', series: lineSeries, points: [{ name: 'Split', cls: 'c-s1', r: 3, opacity: 0.55, data }],
        height: 240, xLabel: 'In-sample Sharpe ratio', yFormat: (v) => F.num(v, 1), xFormat: (v) => F.num(v, 1), tipX: (v) => `In-sample ${F.num(v)}`,
        zeroLine: true, table: false, legend: true, xPad: 0.03,
        ariaLabel: `Out-of-sample against in-sample Sharpe ratio of the in-sample best, slope ${F.num(d.slope)}`,
      });
    }

    // Heat map
    if (r.heatmap && varying.length) {
      const hmHost = h('div');
      const xF = selectField({ label: 'Across', small: true, value: r.heatmap.x, options: varying.map((p) => ({ value: p.key, label: p.label })), onChange: drawHeat });
      const yF = varying.length > 1
        ? selectField({ label: 'Down', small: true, value: r.heatmap.y || '', options: [{ value: '', label: 'None' }, ...varying.map((p) => ({ value: p.key, label: p.label }))], onChange: drawHeat })
        : null;
      const subEl = h('span');
      el.appendChild(card({ title: 'Sharpe ratio across the grid', sub: subEl, body: [h('div', { class: 'controls' }, xF.el, yF ? yF.el : null), h('div', { class: 'mt-12' }, hmHost)], cls: 'mt-16' }));
      function drawHeat() {
        let xk = xF.value(), yk = yF ? yF.value() : '';
        if (yk === xk) yk = '';
        const px = P[xk], py = yk ? P[yk] : null;
        const xv = r.grid[xk], yv = py ? r.grid[yk] : [null];
        const sum = yv.map(() => xv.map(() => 0)), cnt = yv.map(() => xv.map(() => 0));
        for (const c of r.configs) {
          const j = xv.indexOf(c.params[xk]), i = py ? yv.indexOf(c.params[yk]) : 0;
          if (i < 0 || j < 0 || !finite(c.sharpe)) continue;
          sum[i][j] += c.sharpe; cnt[i][j] += 1;
        }
        const matrix = sum.map((row, i) => row.map((s, j) => (cnt[i][j] ? s / cnt[i][j] : null)));
        const averaged = cnt.some((row) => row.some((n) => n > 1));
        subEl.textContent = averaged
          ? 'Each cell averages the combinations that share its settings. The outlined cell holds the best combination. A ridge of similar colours is more trustworthy than a lone bright cell.'
          : 'One combination per cell. The outlined cell is the best combination. A ridge of similar colours is more trustworthy than a lone bright cell.';
        clear(hmHost);
        gridHeatmap(hmHost, {
          xLabels: xv.map((v) => paramTick(px, v)), yLabels: py ? yv.map((v) => paramTick(py, v)) : [''],
          xTitle: axisTitle(px), yTitle: py ? axisTitle(py) : '', matrix, counts: cnt, valueName: averaged ? 'Average Sharpe ratio' : 'Sharpe ratio',
          format: (v) => F.num(v, 2), highlight: { row: py ? yv.indexOf(best.params[yk]) : 0, col: xv.indexOf(best.params[xk]) },
          highlightNote: 'Holds the best combination', scaleNote: 'Blue: negative Sharpe ratio. Orange: positive.',
          ariaLabel: `Sharpe ratio by ${px.label.toLowerCase()}${py ? ` and ${py.label.toLowerCase()}` : ''}`,
        });
      }
      drawHeat();
    }

    // Best, median, buy and hold
    const rows = [{ name: N >= 2 ? 'Best' : 'Rule', s: bs, dsr: N >= 2 }];
    if (N >= 2) rows.push({ name: 'Median', s: ms });
    rows.push({ name: 'Buy and hold', s: xs });
    if (r.base) rows.push({ name: 'Base, unscaled', s: r.base.stats });
    el.appendChild(card({
      title: N >= 2 ? 'Best, median and buy and hold' : 'Rule and buy and hold', cls: 'mt-16',
      sub: 'Sharpe intervals are 95% stationary-bootstrap intervals. The best combination\'s interval ignores that it was picked as the best; the deflated Sharpe ratio does not.',
      body: [table([
        { key: 'name', label: 'Series', render: (x) => h('b', { class: 'nowrap', text: x.name }) },
        { key: 'sharpe', label: 'Sharpe', num: true, render: (x) => F.num(x.s.sharpe) },
        { key: 'ci', label: '95% interval', num: true, render: (x) => (x.s.sharpe_ci ? `${F.num(x.s.sharpe_ci[0])} to ${F.num(x.s.sharpe_ci[1])}` : F.NA) },
        { key: 'psr', label: 'Probabilistic', num: true, title: 'Chance the true Sharpe ratio is above zero, on its own', render: (x) => F.pct(x.s.psr, 0) },
        { key: 'dsr', label: 'Deflated', num: true, title: 'The same chance, allowing for every combination tried', render: (x) => (x.dsr ? F.pct(x.s.dsr, 0) : F.NA) },
        { key: 'cagr', label: 'Annual growth', num: true, render: (x) => F.signedPct(x.s.cagr) },
        { key: 'vol', label: 'Volatility', num: true, render: (x) => F.pct(x.s.ann_vol) },
        { key: 'dd', label: 'Max drawdown', num: true, render: (x) => F.pct(x.s.max_drawdown) },
        { key: 'to', label: 'Turnover', num: true, title: 'One-way, times capital per year, after the first purchase', render: (x) => `${F.num(x.s.turnover, 1)}×` },
        { key: 'cost', label: 'Costs a year', num: true, render: (x) => F.pct(x.s.total_cost / years, 2) },
      ], rows, { compact: true })],
    }));

    // Every combination
    const sorted = r.configs.slice().sort((a, b) => (b.sharpe - a.sharpe) || (a.id - b.id));
    const tblHost = h('div');
    let showAll = false;
    const moreBtn = sorted.length > TABLE_ROWS ? button(`Show all ${F.int(sorted.length)}`, { onClick: () => { showAll = !showAll; paintTable(); } }) : null;
    function paintTable() {
      const shown = showAll ? sorted : sorted.slice(0, TABLE_ROWS);
      replace(tblHost, table([
        { key: 'rank', label: '#', num: true, render: (c) => F.int(sorted.indexOf(c) + 1) },
        ...R.params.filter((p) => varying.includes(p) || !varying.length).map((p) => ({ key: p.key, label: p.label, num: p.type !== 'boolean', render: (c) => paramText(p, c.params[p.key]) })),
        { key: 'sharpe', label: 'Sharpe', num: true, format: (v) => F.num(v) },
        { key: 'ann_return', label: 'Annual return', num: true, format: (v) => F.signedPct(v) },
        { key: 'ann_vol', label: 'Volatility', num: true, format: (v) => F.pct(v) },
        { key: 'max_drawdown', label: 'Max drawdown', num: true, format: (v) => F.pct(v) },
        { key: 'turnover', label: 'Turnover', num: true, format: (v) => `${F.num(v, 1)}×` },
      ], shown, { compact: true, highlight: (c) => c.id === best.id, caption: `${F.plural(N, 'combination')} ranked by Sharpe ratio${showAll || sorted.length <= TABLE_ROWS ? '' : `, top ${TABLE_ROWS} shown`}` }));
      if (moreBtn) moreBtn.querySelector('span').textContent = showAll ? `Show the top ${TABLE_ROWS}` : `Show all ${F.int(sorted.length)}`;
    }
    paintTable();
    const fixed = R.params.filter((p) => varying.length && !varying.includes(p));
    const describeFixed = (ps) => ps.map((p) => (p.type === 'boolean' ? paramText(p, r.grid[p.key][0]).toLowerCase() : `${p.label.toLowerCase()} ${paramText(p, r.grid[p.key][0])}`)).join(', ');
    el.appendChild(card({
      title: 'Every combination', cls: 'mt-16',
      sub: fixed.length ? `Held fixed: ${describeFixed(fixed)}. Annual return is the average daily return times 252.` : 'Annual return is the average daily return times 252.',
      body: [tblHost, moreBtn ? h('div', { class: 'mt-12' }, moreBtn) : null],
    }));

    // Notes
    if ((r.notes || []).length) {
      el.appendChild(card({ title: 'How to read this', cls: 'mt-16', body: r.notes.map((n) => h('p', { class: 'fine', text: n })) }));
    }
  }
}
