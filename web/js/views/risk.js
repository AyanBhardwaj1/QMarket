// Portfolio risk: headline statistics, VaR/ES model comparison with backtests, charts,
// risk contributions, a correlation heatmap and stress tests with a scenario builder.

import { post } from '../api.js';
import {
  h, clear, pageHead, card, button, icon, table, status, callout, means, stat, asyncPanel,
  segmented, selectField, numberField, textField, validateAll, prefs, toast, tag,
} from '../ui.js';
import { lineChart, heatmap } from '../charts.js';
import { ASSET_CLASS_LABELS } from '../store.js';
import * as F from '../fmt.js';
import { LOOKBACKS, COV_METHODS, COV_EXPLAIN, metaFor, noPortfolio, sectionHead } from './common.js';

export const portfolioAware = true;

const SC_KEY = 'qmd.scenarios';
const HORIZONS = [
  { value: 1, label: '1 day' }, { value: 5, label: '1 week (5 days)' }, { value: 10, label: '2 weeks (10 days)' }, { value: 21, label: '1 month (21 days)' },
];
const PRESETS = [
  { name: 'Equity crash', shocks: [['class:equity', -0.3], ['class:bond', 0.05], ['class:commodity', 0.08]] },
  { name: 'Rates up sharply', shocks: [['class:bond', -0.1], ['class:real_estate', -0.12], ['class:equity', -0.06]] },
  { name: 'Tech sell-off', shocks: [['sector:Technology', -0.3]] },
  { name: 'Everything falls', shocks: [['class:equity', -0.2], ['class:bond', -0.08], ['class:commodity', -0.1], ['class:real_estate', -0.2]] },
];

export async function mount(page, ctx) {
  const { store } = ctx;
  const p = store.active();
  const head = pageHead({
    title: 'Portfolio risk',
    sub: p ? `How much the ${p.name} could lose, which holdings drive that, and how well each loss model has held up when tested on past data.` : 'Measure how much a portfolio could lose.',
    meta: metaFor(ctx, { datasetId: p ? p.dataset : null, portfolio: p }),
  });
  page.appendChild(head);
  if (!p) { page.appendChild(card({ body: [noPortfolio()] })); return; }

  const saved = prefs.get('qmd.risk', {});
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const reload = () => { prefs.set('qmd.risk', controlsValue()); panel.reload(); };
  const confF = segmented({
    label: 'Confidence', value: String(saved.confidence || 0.99),
    options: [{ value: '0.95', label: '95%' }, { value: '0.99', label: '99%' }, { value: '0.995', label: '99.5%' }], onChange: reload,
  });
  const horF = selectField({ label: 'Horizon', value: saved.horizon_days || 1, options: HORIZONS, onChange: reload });
  const lbF = selectField({ label: 'History used', value: saved.lookback_days ?? 756, options: LOOKBACKS, onChange: reload });
  const covF = selectField({ label: 'Correlation estimate', value: saved.cov_method || 'ledoit_wolf', options: COV_METHODS, onChange: reload });
  function controlsValue() {
    return { confidence: Number(confF.value()), horizon_days: Number(horF.value()), lookback_days: Number(lbF.value()), cov_method: covF.value() };
  }
  page.appendChild(h('section', { class: 'card', 'aria-label': 'Risk settings' },
    h('div', { class: 'controls' }, confF.el, horF.el, lbF.el, covF.el, h('div', { style: { flex: 1 } }), statusEl)));

  // Scenario state survives reloads of this page.
  let scenarios = prefs.get(SC_KEY, null);
  if (!Array.isArray(scenarios)) scenarios = PRESETS.slice(0, 2).map((s) => ({ name: s.name, shocks: s.shocks }));
  let datasetFull = null;
  try { datasetFull = await store.loadDataset(p.dataset, ctx.signal); } catch { datasetFull = null; }

  const panel = asyncPanel({
    statusEl,
    loadingText: 'Measuring risk',
    errorTitle: 'Risk could not be computed',
    load: (signal) => post('/api/risk', { portfolio: p.id, ...controlsValue(), scenarios: expandScenarios(scenarios, datasetFull) }, { signal }),
    render: (r, el) => render(r, el),
  });
  page.appendChild(h('div', { class: 'mt-16' }, panel.el));
  panel.reload();

  function render(r, el) {
    const meta = head.querySelector('.page-meta');
    if (meta && r.as_of && !meta.querySelector('[data-asof]')) meta.appendChild(h('span', { class: 'badge', 'data-asof': '1', text: `Data to ${F.date(r.as_of)}` }));
    const s = r.stats || {};
    const conf = controlsValue().confidence;
    const hz = controlsValue().horizon_days;
    const hasValue = typeof r.value === 'number';
    const md = hasValue && Math.abs(r.value) >= 10000 ? 0 : 2;
    const money = (v) => F.money(v, md);
    const smoney = (v) => F.signedMoney(v, md);

    // The volatility model behind the filtered-HS estimates: GJR when it is the
    // recommended model, otherwise plain GARCH.
    const fitOf = (key) => { const m = (r.var || []).find((v) => v.model === key); return m && m.fit ? m.fit : null; };
    const gf = (r.recommended_model === 'fhs_gjr' && fitOf('fhs_gjr')) || fitOf('fhs_garch');
    const volTile = gf && typeof gf.next_day_vol === 'number' && typeof gf.long_run_vol === 'number' ? (() => {
      const ratio = gf.next_day_vol / gf.long_run_vol;
      const word = ratio > 1.15 ? 'above' : ratio < 0.87 ? 'below' : 'close to';
      const hl = typeof gf.half_life_days === 'number' && gf.half_life_days >= 5 ? ` · half-life ${F.int(gf.half_life_days)} days` : '';
      return stat({ label: 'Volatility forecast', value: F.pct(gf.next_day_vol), tone: ratio > 1.15 ? 'bad' : null,
        sub: `Long-run ${F.pct(gf.long_run_vol)}${hl}`,
        means: `Tomorrow's GARCH forecast, annualised: ${word} the long-run level.` });
    })() : null;

    el.appendChild(h('div', { class: 'stats' },
      stat({ label: 'Value', value: hasValue ? F.money(r.value) : F.NA, sub: typeof r.cash_weight === 'number' ? `${F.pct(r.cash_weight)} in cash` : null }),
      stat({ label: 'Annual return', value: F.signedPct(s.ann_return), sub: typeof s.cagr === 'number' ? `Compound ${F.pct(s.cagr)} a year` : null, means: 'Average yearly gain over the history used.' }),
      stat({ label: 'Annual volatility', value: F.pct(s.ann_vol), means: `A typical year lands within about ±${F.pct(s.ann_vol, 0)} of the average.` }),
      volTile,
      stat({ label: 'Sharpe ratio', value: F.num(s.sharpe), sub: `Sortino ${F.num(s.sortino)}`, means: 'Return per unit of volatility. Sortino counts only downside swings.' }),
      stat({ label: 'Max drawdown', value: F.pct(s.max_drawdown), tone: 'bad', sub: `Calmar ${F.num(s.calmar)}`, means: 'Worst fall from a peak. Calmar is yearly return divided by it.' }),
      stat({ label: 'Probabilistic Sharpe', value: F.pct(s.psr, 0), means: 'Chance that the true Sharpe ratio is above zero, given the sample length, skew and fat tails.' }),
      stat({ label: 'Shape of returns', value: `${F.num(s.skew)} / ${F.num(s.excess_kurtosis, 1)}`, small: true, sub: 'Skew / excess kurtosis', means: s.excess_kurtosis > 1 ? 'Fat tails: extreme days happen more often than a bell curve predicts.' : 'Close to a bell curve in the tails.' }),
      stat({ label: 'Best and worst day', value: `${F.signedPct(s.best_day)} / ${F.signedPct(s.worst_day)}`, small: true, sub: `${F.int(s.n_days)} trading days` })));

    // ---- VaR and ES
    const vars = r.var || [];
    const rec = vars.find((v) => v.model === r.recommended_model) || null;
    const anyPass = vars.some((v) => v.backtest && v.backtest.pass);
    const confWord = F.pct(conf, conf === 0.995 ? 1 : 0);
    const hzWord = hz === 1 ? 'one day' : `${hz} trading days`;
    const tail = F.pct(1 - conf, conf === 0.995 ? 1 : 0);
    const summary = rec ? h('div', { class: 'grid cols-2', style: { alignItems: 'center' } },
      h('div', null, h('div', { class: 'row', style: { alignItems: 'baseline', gap: '12px' } },
        h('span', { class: 'hero-value', text: hasValue ? money(rec.var_value) : F.pct(rec.var, 2) }),
        h('span', { class: 'muted', text: hasValue ? `${F.pct(rec.var, 2)} of value` : 'of value' })),
        h('p', { class: 'fine mt-8', text: `Loss limit at ${confWord} over ${hzWord}. Estimated with ${rec.label}.` })),
      h('div', { class: 'stack', style: { gap: '8px' } },
      means(`With ${confWord} confidence, the loss over ${hzWord} should not exceed this. On the worst ${tail} of occasions the average loss is about `,
        h('strong', { text: hasValue ? money(rec.es_value) : F.pct(rec.es, 2) }), ` (${F.pct(rec.es, 2)}), the expected shortfall.`),
      rec.backtest ? h('div', null, rec.backtest.pass ? status('good', 'Passes its backtest') : status('warn', 'Fails its backtest'),
        h('span', { class: 'fine', text: ` ${F.int(rec.backtest.exceptions)} losses beyond VaR in ${F.int(rec.backtest.days)} days; ${F.num(rec.backtest.expected, 1)} expected.` })) : null)) : null;

    const varTable = table([
      { key: 'label', label: 'Model', render: (v) => h('div', { class: 'model-cell' }, h('span', { text: v.label }), v.model === r.recommended_model ? tag('Recommended') : null) },
      { key: 'var', label: `VaR ${confWord}`, num: true, render: (v) => cellMoney(v.var_value, v.var, md) },
      { key: 'es', label: 'Exp. shortfall', num: true, render: (v) => cellMoney(v.es_value, v.es, md) },
      { key: 'exc', label: 'Misses / expected', num: true, render: (v) => (v.backtest ? `${F.int(v.backtest.exceptions)} / ${F.num(v.backtest.expected, 1)}` : F.NA), sub: (v) => (v.backtest ? `in ${F.int(v.backtest.days)} days` : '') },
      { key: 'kupiec', label: 'Count test p', num: true, title: 'Kupiec: are there as many misses as the confidence level implies?', render: (v) => F.pval(v.backtest && v.backtest.kupiec_p) },
      { key: 'chr', label: 'Clustering p', num: true, title: 'Christoffersen: do misses bunch together?', render: (v) => F.pval(v.backtest && v.backtest.christoffersen_p) },
      { key: 'pass', label: 'Backtest', render: (v) => (!v.backtest ? status('neutral', 'Not enough history') : v.backtest.pass ? status('good', 'Pass') : status('bad', 'Rejected')), sub: (v) => (v.backtest && typeof v.backtest.cc_p === 'number' ? `combined p ${F.pval(v.backtest.cc_p)}` : '') },
    ], vars, { highlight: (v) => v.model === r.recommended_model, caption: `Backtest: each day is forecast from the 500 days before it and checked against what happened.${hz > 1 ? ' Backtests are run at one day.' : ''}` });

    el.appendChild(h('div', { class: 'section' }, sectionHead('Loss estimates', 'Value at risk (VaR) is a loss threshold; expected shortfall (ES) is the average loss beyond it. Five models are compared, and each is tested on the past.'),
      h('div', { class: 'stack' },
        card({ title: 'Recommended estimate', body: [summary || h('p', { class: 'means', text: 'No estimate available.' })] }),
        card({
          title: 'Model comparison',
          sub: 'A model is rejected when its misses were too many, too few or too clustered to be chance (combined p below 0.05).',
          body: [varTable, !anyPass && vars.length ? h('div', { class: 'mt-12' }, callout('warn', 'Every model failed its backtest', h('p', { text: 'The recommendation is the least rejected model. Losses in this history were harder to predict than any model assumed, so treat the numbers as optimistic.' }))) : null,
            (r.notes || []).length ? h('ul', { class: 'notes mt-12' }, r.notes.map((n) => h('li', { text: n }))) : null],
        }))));

    // ---- Charts
    const chartsSec = h('div', { class: 'section' }, sectionHead('History', 'How the portfolio would have behaved with today\'s weights held throughout.'));
    const eqHost = h('div'), ddHost = h('div'), rvHost = h('div');
    chartsSec.append(card({ title: 'Value', body: [eqHost] }),
      h('div', { class: 'grid cols-2 mt-16' },
        card({ title: 'Drawdown', sub: 'Distance below the previous peak.', body: [ddHost] }),
        card({ title: 'Rolling volatility', sub: 'Annualised over the trailing 63 trading days (about three months).', body: [rvHost] })));
    el.appendChild(chartsSec);
    const eq = r.equity || { dates: [], values: [] };
    lineChart(eqHost, { xType: 'date', x: eq.dates, series: [{ name: hasValue ? 'Value' : 'Growth of 1', y: eq.values, cls: 'c-own', area: true }], height: 260, yFormat: (v) => (hasValue ? F.compact(v) : F.num(v, 2)), tipX: F.date, ariaLabel: 'Portfolio value over time' });
    const dd = r.drawdown || { dates: [], values: [] };
    lineChart(ddHost, { xType: 'date', x: dd.dates, series: [{ name: 'Drawdown', y: dd.values, cls: 'c-s2', area: true, fmt: (v) => F.pct(v, 1) }], height: 220, yMax: 0, yFormat: (v) => F.pct(v, 0), tipX: F.date, ariaLabel: 'Drawdown over time' });
    const rv = r.rolling_vol || { dates: [], values: [] };
    lineChart(rvHost, {
      xType: 'date', x: rv.dates, series: [{ name: 'Volatility', y: rv.values, cls: 'c-s1', fmt: (v) => F.pct(v, 1) }], height: 220, includeZero: true,
      yFormat: (v) => F.pct(v, 0), tipX: F.date, ariaLabel: 'Rolling volatility',
      hlines: typeof s.ann_vol === 'number' ? [{ y: s.ann_vol, label: `Average ${F.pct(s.ann_vol, 0)}` }] : [],
    });

    // ---- Risk contributions and correlation
    const rc = (r.risk_contributions || []).slice().sort((a, b) => b.pct - a.pct);
    const maxV = Math.max(0.0001, ...rc.map((x) => Math.max(x.weight, x.pct)));
    const top = rc[0];
    const bars = h('div', { class: 'bars' }, rc.map((x) => h('div', { class: 'bar-row' },
      h('div', { class: 'bar-label', title: x.symbol }, x.symbol, h('small', { text: `vol ${F.pct(x.vol, 0)}` })),
      h('div', { class: 'bar-track', 'aria-hidden': 'true' },
        h('div', { class: 'bar-fill f-other', style: { width: `${Math.max(0, (x.weight / maxV) * 100)}%` } }),
        h('div', { class: ['bar-fill', x.pct < 0 ? 'f-neg' : 'f-s1'], style: { width: `${Math.max(0.5, (Math.abs(x.pct) / maxV) * 100)}%` } })),
      h('div', { class: 'bar-vals' }, h('b', { text: F.pct(x.pct) }), h('div', { text: `weight ${F.pct(x.weight)}` })))));
    const corr = r.correlation || {};
    const heatHost = h('div', { class: 'heatmap-wrap' });
    el.appendChild(h('div', { class: 'section' }, sectionHead('Where the risk comes from'),
      h('div', { class: 'grid cols-2' },
        card({
          title: 'Risk contributions', sub: 'Share of total portfolio volatility from each holding, next to its share of value.',
          body: [h('div', { class: 'bars-legend' }, h('span', null, h('span', { class: 'key-block c-other' }), 'Weight'), h('span', null, h('span', { class: 'key-block c-s1' }), 'Share of risk')),
            rc.length ? bars : h('p', { class: 'means', text: 'No risky holdings.' }),
            top ? h('p', { class: 'means mt-16' }, h('strong', { text: top.symbol }), ` carries ${F.pct(top.pct, 0)} of the risk on ${F.pct(top.weight, 0)} of the value.${top.pct > top.weight * 1.5 ? ' It dominates how the portfolio moves.' : ''}`) : null],
        }),
        card({
          title: 'Correlation', sub: corr.method ? `${(COV_METHODS.find((c) => c.value === corr.method) || {}).label || corr.method}${typeof corr.shrinkage === 'number' ? `, shrinkage ${F.num(corr.shrinkage, 2)}` : ''}` : null,
          body: [heatHost, h('p', { class: 'means mt-12', text: typeof corr.shrinkage === 'number' ? `The sample correlations were pulled ${F.pct(corr.shrinkage, 0)} of the way toward a simpler target, which makes them more stable out of sample.` : (COV_EXPLAIN[corr.method] || '') })],
        }))));
    if (corr.symbols && corr.symbols.length) heatmap(heatHost, { labels: corr.symbols, matrix: corr.matrix, ariaLabel: 'Correlation matrix of holdings' });

    // ---- Stress
    const st = r.stress || {};
    const valCol = (k) => ({ key: k, label: 'Change in value', num: true, render: (x) => h('span', { class: x[k] < 0 ? 'neg' : 'pos', text: x[k] === null || x[k] === undefined ? F.NA : smoney(x[k]) }) });
    const retCol = { key: 'return', label: 'Return', num: true, render: (x) => h('span', { class: x.return < 0 ? 'neg' : 'pos', text: F.signedPct(x.return, 2) }) };
    const stressSec = h('div', { class: 'section' }, sectionHead('Stress tests', 'The worst moments in the history used, and what-if scenarios you define.'));
    stressSec.appendChild(h('div', { class: 'grid cols-2' },
      card({ title: 'Worst days', body: [table([{ key: 'date', label: 'Date', format: F.date, cls: 'nowrap' }, retCol, ...(hasValue ? [valCol('value')] : [])], st.worst_days || [], { compact: true })] }),
      card({ title: 'Worst 21-day windows', sub: 'Non-overlapping, about one month each.', body: [table([{ key: 'start', label: 'Period', render: (x) => `${F.date(x.start)} to ${F.date(x.end)}`, cls: 'nowrap' }, retCol, ...(hasValue ? [valCol('value')] : [])], st.worst_windows || [], { compact: true })] })));
    const scenRows = st.scenarios || [];
    stressSec.appendChild(h('div', { class: 'grid cols-side mt-16' },
      scenarioBuilder(),
      card({
        title: 'Scenario results', sub: 'Each scenario applies an instant shock to the current holdings. Cash is unaffected.',
        body: [table([
          { key: 'name', label: 'Scenario', render: (x) => h('b', { text: x.name }) },
          retCol,
          ...(hasValue ? [valCol('value')] : []),
          {
            key: 'by_symbol', label: 'Biggest effects', render: (x) => {
              const ent = Object.entries(x.by_symbol || {}).filter(([, v]) => v !== 0).sort((a, b) => Math.abs(b[1]) - Math.abs(a[1])).slice(0, 3);
              return ent.length ? ent.map(([k, v]) => `${k} ${F.signedPct(v, 1)}`).join(', ') : F.NA;
            },
          },
        ], scenRows, { empty: 'No scenarios. Add one on the left.' }),
        h('p', { class: 'fine mt-12', text: 'Biggest effects are contributions to the portfolio return, in percentage points.' })],
      })));
    el.appendChild(stressSec);
  }

  function scenarioBuilder() {
    const listEl = h('div', { class: 'stack', style: { gap: '8px' } });
    const nameF = textField({ label: 'Scenario name', value: '', placeholder: 'For example, Tech down 30%', maxLength: 60 });
    const shockRows = h('div', { class: 'stack', style: { gap: '8px' } });
    const shocks = [];
    const targets = targetOptions(datasetFull, p);
    function addShock(target, value) {
      const tF = selectField({ label: 'Applies to', options: targets, value: target || (targets[0] && targets[0].options[0] ? targets[0].options[0].value : '') });
      const vF = numberField({ label: 'Shock', value: value ?? -0.2, percent: true, unit: '%', min: -1, max: 5, describe: 'a shock in percent' });
      const rm = h('button', { class: 'icon-btn', type: 'button', 'aria-label': 'Remove this shock', style: { alignSelf: 'flex-end' } }, icon('trash'));
      const row = h('div', { style: { display: 'grid', gridTemplateColumns: 'minmax(0, 1.4fr) minmax(0, 1fr) 44px', gap: '8px', alignItems: 'end' } }, tF.el, vF.el, rm);
      const item = { tF, vF, row };
      rm.addEventListener('click', () => { shocks.splice(shocks.indexOf(item), 1); row.remove(); });
      shocks.push(item);
      shockRows.appendChild(row);
    }
    addShock();
    function renderList() {
      clear(listEl);
      if (!scenarios.length) { listEl.appendChild(h('p', { class: 'fine', text: 'No scenarios yet.' })); return; }
      scenarios.forEach((sc, i) => {
        listEl.appendChild(h('div', { class: 'list-item', style: { cursor: 'default' } },
          h('span', { class: 'li-main' }, h('span', { class: 'li-title', text: sc.name }), h('span', { class: 'li-sub', text: sc.shocks.map(([t, v]) => `${targetLabel(t)} ${F.signedPct(v, 0)}`).join(', ') })),
          h('button', { class: 'icon-btn', type: 'button', 'aria-label': `Remove scenario ${sc.name}`, on: { click: () => { scenarios.splice(i, 1); saveAndRun(); } } }, icon('trash'))));
      });
    }
    function saveAndRun() { prefs.set(SC_KEY, scenarios); renderList(); panel.reload(); }
    renderList();
    const addBtn = button('Add and run', { kind: 'primary', type: 'submit' });
    const form = h('form', { novalidate: true, class: 'stack', style: { gap: '12px' } },
      nameF.el, shockRows,
      h('div', { class: 'row' }, button('Add a shock', { iconName: 'plus', onClick: () => addShock() })),
      h('div', { class: 'form-actions', style: { marginTop: 0 } }, addBtn));
    form.addEventListener('submit', (e) => {
      e.preventDefault();
      if (!validateAll([nameF, ...shocks.map((s) => s.vF)])) return;
      if (!shocks.length) { toast('Add at least one shock.', 'warn'); return; }
      scenarios.push({ name: nameF.value(), shocks: shocks.map((s) => [s.tF.value(), s.vF.value()]) });
      nameF.set('');
      saveAndRun();
    });
    return card({
      title: 'Scenario builder', sub: 'Shock an asset class, a sector or a single holding. A more specific shock overrides a broader one.',
      body: [h('div', { class: 'presets' }, PRESETS.map((pr) => button(pr.name, {
        cls: 'btn-compact', onClick: () => {
          if (scenarios.some((s) => s.name === pr.name)) { toast(`"${pr.name}" is already in the list.`, 'info'); return; }
          scenarios.push({ name: pr.name, shocks: pr.shocks }); saveAndRun();
        },
      }))), h('div', { class: 'mt-16' }, listEl), h('hr', { class: 'divider' }), form],
    });
  }
}

function cellMoney(value, frac, digits) {
  if (value === null || value === undefined) return F.pct(frac, 2);
  return h('span', null, F.money(value, digits), h('span', { class: 'cell-sub', text: F.pct(frac, 2) }));
}

function targetLabel(t) {
  if (t.startsWith('class:')) return `All ${(ASSET_CLASS_LABELS[t.slice(6)] || t.slice(6)).toLowerCase()}`;
  if (t.startsWith('sector:')) return t.slice(7);
  return t;
}

function targetOptions(ds, p) {
  if (!ds) return [{ group: 'Holdings', options: (p.holdings || []).map((x) => ({ value: x.symbol, label: x.symbol })) }];
  const held = new Set((p.holdings || []).map((x) => x.symbol));
  const classes = [...new Set(ds.assets.map((a) => a.asset_class))];
  const sectors = [...new Set(ds.assets.map((a) => a.sector).filter(Boolean))];
  return [
    { group: 'Asset classes', options: classes.map((c) => ({ value: 'class:' + c, label: `All ${(ASSET_CLASS_LABELS[c] || c).toLowerCase()}` })) },
    { group: 'Sectors', options: sectors.map((s) => ({ value: 'sector:' + s, label: s })) },
    { group: 'Holdings', options: ds.assets.filter((a) => held.has(a.symbol)).map((a) => ({ value: a.symbol, label: `${a.symbol} · ${a.name}` })) },
  ].filter((g) => g.options.length);
}

/** Turn class, sector and symbol shocks into per-symbol shocks for the API. */
function expandScenarios(scenarios, ds) {
  if (!scenarios.length) return [];
  return scenarios.map((sc) => {
    const out = {};
    const order = (t) => (t.startsWith('class:') ? 0 : t.startsWith('sector:') ? 1 : 2);
    const sorted = sc.shocks.slice().sort((a, b) => order(a[0]) - order(b[0]));
    for (const [t, v] of sorted) {
      if (!ds) { if (!t.includes(':')) out[t] = v; continue; }
      for (const a of ds.assets) {
        if ((t.startsWith('class:') && a.asset_class === t.slice(6)) || (t.startsWith('sector:') && a.sector === t.slice(7)) || a.symbol === t) out[a.symbol] = v;
      }
    }
    return { name: sc.name, shocks: out };
  });
}
