// Market regimes: a hidden Markov model of daily returns that splits the history into
// calm and turbulent spells, with today's regime, tomorrow's odds and the risk that implies.

import { post } from '../api.js';
import { h, pageHead, card, table, callout, stat, asyncPanel, segmented, selectField, prefs, tag } from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';
import { LOOKBACKS, metaFor, noPortfolio, sectionHead } from './common.js';

export const portfolioAware = true;

const PREF_KEY = 'qmd.regimes';
const NAMES = { calm: 'Calm', normal: 'Normal', turbulent: 'Turbulent', single: 'Single regime' };
const COUNTS = [
  { value: 0, label: 'Chosen by BIC (up to 3)' },
  { value: 2, label: 'Two: calm and turbulent' },
  { value: 3, label: 'Three: calm, normal, turbulent' },
];

/** Colour class of state i of K: calm blue, normal grey, turbulent orange. */
function stateClass(i, K) {
  if (K === 1) return 'c-other';
  if (i === 0) return 'c-s1';
  return i === K - 1 ? 'c-s2' : 'c-other';
}
const stateName = (s) => NAMES[s.label] || s.label;
/** Calm days are most of the history, so they get the lightest shade and turbulent spells stand out. */
const shadeOpacity = (i, K) => (i === 0 ? 0.08 : i === K - 1 ? 0.24 : 0.16);
const days = (v) => (typeof v === 'number' && Number.isFinite(v) ? F.plural(Math.max(1, Math.round(v)), 'day') : F.NA);

export async function mount(page, ctx) {
  const { store } = ctx;
  const p = store.active();
  const head = pageHead({
    title: 'Market regimes',
    sub: p ? `Whether the ${p.name} is in a calm or a turbulent spell, how long such spells tend to last, and what that means for tomorrow's risk.` : 'Find calm and turbulent spells in a portfolio\'s history.',
    meta: metaFor(ctx, { datasetId: p ? p.dataset : null, portfolio: p }),
  });
  page.appendChild(head);
  if (!p) { page.appendChild(card({ body: [noPortfolio()] })); return; }

  const saved = prefs.get(PREF_KEY, {});
  const ds = store.dataset(p.dataset);
  const held = (p.holdings || []).map((x) => x.symbol);
  const symbols = ds && Array.isArray(ds.symbols) ? ds.symbols : held;
  const others = symbols.filter((s) => !held.includes(s));
  const symOptions = [
    { group: 'Holdings', options: held.filter((s) => symbols.includes(s)).map((s) => ({ value: s, label: s })) },
    { group: 'Other assets in the dataset', options: others.map((s) => ({ value: s, label: s })) },
  ].filter((g) => g.options.length);
  const firstSym = held.find((s) => symbols.includes(s)) || symbols[0] || '';

  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const reload = () => { prefs.set(PREF_KEY, controlsValue()); syncControls(); panel.reload(); };
  const subjF = segmented({
    label: 'Analyse', value: saved.subject === 'symbol' && symbols.length ? 'symbol' : 'portfolio',
    options: [{ value: 'portfolio', label: 'Whole portfolio' }, { value: 'symbol', label: 'One asset', disabled: !symbols.length }], onChange: reload,
  });
  const symF = selectField({ label: 'Asset', value: symbols.includes(saved.symbol) ? saved.symbol : firstSym, options: symOptions, onChange: reload });
  const lbF = selectField({ label: 'History used', value: saved.lookback_days ?? 0, options: LOOKBACKS, onChange: reload });
  const kF = selectField({ label: 'Number of regimes', value: saved.states ?? 0, options: COUNTS, onChange: reload });
  function controlsValue() {
    return { subject: subjF.value(), symbol: symF.value(), lookback_days: Number(lbF.value()), states: Number(kF.value()) };
  }
  function syncControls() { symF.el.hidden = subjF.value() !== 'symbol'; }
  syncControls();
  page.appendChild(h('section', { class: 'card', 'aria-label': 'Regime settings' },
    h('div', { class: 'controls' }, subjF.el, symF.el, lbF.el, kF.el, h('div', { style: { flex: 1 } }), statusEl)));

  function request() {
    const c = controlsValue();
    const body = c.subject === 'symbol' ? { dataset: p.dataset, symbol: c.symbol } : { portfolio: p.id };
    body.lookback_days = c.lookback_days;
    if (c.states) body.states = c.states;
    return body;
  }
  const panel = asyncPanel({
    statusEl,
    loadingText: 'Fitting regime models',
    errorTitle: 'Regimes could not be estimated',
    load: (signal) => post('/api/regimes', request(), { signal }),
    render: (r, el) => render(r, el),
  });
  page.appendChild(h('div', { class: 'mt-16' }, panel.el));
  panel.reload();

  function render(r, el) {
    const meta = head.querySelector('.page-meta');
    if (meta && r.as_of && !meta.querySelector('[data-asof]')) meta.appendChild(h('span', { class: 'badge', 'data-asof': '1', text: `Data to ${F.date(r.as_of)}` }));
    const states = r.states || [];
    const K = states.length;
    const c = r.current || {};
    const cur = states[c.state] || null;
    const subj = r.subject || {};
    const isSymbol = subj.kind === 'symbol';
    const who = isSymbol ? subj.symbol : 'the portfolio';
    const hasValue = typeof r.value === 'number';

    // ---- Current regime
    if (K > 1 && cur) {
      const name = stateName(cur);
      const avg = cur.avg_spell_days;
      const path = r.viterbi || [];
      const completed = cur.spells > 1 || (path.length > 0 && path[path.length - 1].state !== c.state);
      const past = completed
        ? `${name} spells have lasted ${days(avg)} on average.`
        : `This is the first ${name.toLowerCase()} spell in the history used.`;
      el.appendChild(callout(cur.label === 'turbulent' ? 'warn' : 'info', `${name} since ${F.date(c.since)} (${F.pct(c.probability, 0)})`,
        h('p', { text: `${past} The model puts the chance that ${who} is still ${name.toLowerCase()} tomorrow at ${F.pct(c.prob_stay, 0)}.` })));
    } else {
      const ms = r.models || [];
      const rawBest = ms.reduce((b, m) => (typeof m.bic === 'number' && (!b || m.bic < b.bic) ? m : b), null);
      const shortLived = rawBest && rawBest.states > 1 && !rawBest.persistent;
      el.appendChild(callout('info', 'No distinct regimes',
        h('p', {
          text: shortLived
            ? `Over the history used, the switching models that fit ${who} better spend their extra regime on single large moves that are over within a day or two, not on lasting spells. One bell curve describes the daily returns instead.`
            : `Over the history used, one bell curve describes the daily returns of ${who} as well as a model that switches between calm and turbulent spells, once its extra parameters are paid for.`,
        })));
    }
    const varText = hasValue && typeof c.var_99_next_day_value === 'number' ? F.money(c.var_99_next_day_value, Math.abs(c.var_99_next_day_value) >= 10000 ? 0 : 2) : F.pct(c.var_99_next_day, 2);
    const chosen = (r.models || []).find((m) => m.states === K);
    el.appendChild(h('div', { class: 'stats mt-16' },
      stat({ label: 'Regime today', value: cur ? stateName(cur) : F.NA, sub: K > 1 ? `${F.pct(c.probability, 0)} probability` : null, means: 'From data up to today only.' }),
      K > 1 ? stat({ label: 'Same regime tomorrow', value: F.pct(c.prob_stay, 0), sub: cur ? `Typical ${cur.label === 'single' ? '' : stateName(cur).toLowerCase() + ' '}spell ${days(cur.expected_duration_days)}` : null, means: 'Chance that tomorrow is in today\'s regime.' }) : null,
      stat({ label: 'Next-day 99% VaR', value: varText, sub: hasValue ? `${F.pct(c.var_99_next_day, 2)} of value` : isSymbol ? 'of the price' : 'of value', means: K > 1 ? 'Loss not exceeded on 99 days in 100, from tomorrow\'s mix of regimes.' : 'Loss not exceeded on 99 days in 100, from one bell curve of daily returns.' }),
      stat({ label: 'Regimes found', value: F.int(K), sub: !r.models || r.models.length < 2 ? 'Fixed' : r.selected_states !== r.bic_states ? `Fixed; BIC would choose ${F.int(r.bic_states)}` : controlsValue().states ? 'Fixed; BIC agrees' : 'Chosen by BIC',
        means: `${F.int(r.n_obs)} daily returns from ${F.date(r.start)}.${chosen && !chosen.converged ? ' The fit stopped at its iteration limit.' : ''}` })));

    // ---- Charts
    const price = r.price || { dates: [], values: [] };
    const segs = r.viterbi || [];
    const regions = segs.map((s, i) => ({
      x0: i === 0 && price.dates.length ? price.dates[0] : s.start,
      x1: i + 1 < segs.length ? segs[i + 1].start : s.end,
      cls: stateClass(s.state, K), name: states[s.state] ? stateName(states[s.state]) : null,
      opacity: shadeOpacity(s.state, K),
    }));
    const legendKeys = states.map((s, i) => ({ name: stateName(s), cls: stateClass(i, K) }));
    const levelName = price.kind === 'price' ? 'Price' : price.kind === 'value' ? 'Value' : 'Growth of 1';
    const priceHost = h('div'), probHost = h('div');
    const title = isSymbol ? `${subj.symbol} by regime` : `${levelName} by regime`;
    el.appendChild(h('div', { class: 'section' },
      sectionHead('History', K > 1 ? 'Shading marks the most likely regime on each day, and the lower chart how sure the model is. Both look at the whole history, later days included.' : 'One regime covers the whole history.'),
      card({ title, sub: isSymbol ? 'Daily closing price.' : 'Today\'s weights held throughout.', body: [priceHost, K > 1 ? h('div', { class: 'mt-16' }, h('h3', { class: 'card-title', style: { fontSize: '15px' }, text: 'Probability of each regime' }), probHost) : null] })));
    const yFmt = price.kind === 'value' ? (v) => F.compact(v) : (v) => F.num(v, 2);
    const x0 = F.parseDate(price.dates[0]), x1 = F.parseDate(price.dates[price.dates.length - 1]);
    lineChart(priceHost, {
      xType: 'date', x: price.dates, height: 280, tipX: F.date, yFormat: yFmt,
      series: [{ name: levelName, y: price.values, cls: 'c-text', fmt: price.kind === 'value' ? (v) => F.money(v, 0) : (v) => F.num(v, 2) }],
      regions: K > 1 ? regions : [], regionLegend: K > 1 ? legendKeys : [], regionLabel: 'Regime', legend: K > 1,
      ariaLabel: `${title}, shaded by the most likely regime on each day`,
    });
    if (K > 1) {
      const pr = r.probabilities || { dates: [], smoothed: [] };
      const n = pr.dates.length;
      const below = new Array(n).fill(0);  // turbulent at the bottom, so its probability reads off the axis
      const bands = new Array(K);
      for (let i = K - 1; i >= 0; i--) {
        const vals = pr.smoothed[i] || [];
        const lo = below.slice();
        const hi = lo.map((v, t) => Math.min(1, v + (vals[t] || 0)));
        for (let t = 0; t < n; t++) below[t] = hi[t];
        bands[i] = { name: stateName(states[i]), x: pr.dates, lo, hi, values: vals, cls: stateClass(i, K), opacity: 0.6, fmt: (v) => F.pct(v, 0) };
      }
      lineChart(probHost, {
        xType: 'date', height: 170, tipX: F.date, bands, yMin: 0, yMax: 1, yTicks: 3, yFormat: (v) => F.pct(v, 0),
        xMin: Number.isFinite(x0) ? x0 : undefined, xMax: Number.isFinite(x1) ? x1 : undefined,
        legend: true, ariaLabel: 'Smoothed probability of each regime over time',
      });
    }

    // ---- One card per regime
    if (K > 1) {
      el.appendChild(h('div', { class: 'section' },
        sectionHead('The regimes', 'Each regime is a bell curve of daily returns with its own average and spread; the model switches between them at random, with the odds below.'),
        h('div', { class: ['grid', K === 3 ? 'cols-3' : 'cols-2'] }, states.map((s, i) => stateCard(s, i, K)))));
    }

    // ---- Transitions and model choice
    const A = r.transition || [];
    const transTable = table([
      { key: 'from', label: 'From \u2193  to \u2192', render: (row) => h('span', { class: 'nowrap' }, h('span', { class: `key-block ${stateClass(row.i, K)}`, 'aria-hidden': 'true', style: { marginRight: '8px', verticalAlign: '-1px' } }), stateName(states[row.i])) },
      ...states.map((s, j) => ({ key: `to${j}`, label: stateName(s), num: true, render: (row) => h(row.i === j ? 'b' : 'span', { text: F.pct(A[row.i] && A[row.i][j], 1) }) })),
    ], states.map((s, i) => ({ i })), { compact: true, caption: 'Chance of moving from the regime on the left to the one on top by the next trading day.' });
    const models = r.models || [];
    const bestBic = Math.min(...models.map((m) => (typeof m.bic === 'number' ? m.bic : Infinity)));
    const modelTable = table([
      { key: 'states', label: 'Regimes', num: true, render: (m) => F.int(m.states), sub: (m) => `${F.int(m.n_params)} params` },
      { key: 'loglik', label: 'Log-lik.', title: 'Log-likelihood: higher means a closer fit', num: true, render: (m) => F.num(m.loglik, 0) },
      { key: 'bic', label: 'BIC', num: true, render: (m) => F.num(m.bic, 0), sub: (m) => (Number.isFinite(bestBic) && m.bic !== bestBic ? `+${F.num(m.bic - bestBic, 1)}` : 'lowest') },
      {
        key: 'note', label: 'Verdict', render: (m) => (m.states === K ? tag('Used') : h('span', { class: 'muted', text: !m.persistent ? 'Set aside' : 'Not chosen' })),
        sub: (m) => (!m.persistent && typeof m.min_expected_duration_days === 'number' ? `A state lasts ${F.num(m.min_expected_duration_days, 1)} days` : !m.converged ? 'Stopped at the iteration limit' : ''),
      },
    ], models, { compact: true, highlight: (m) => m.states === K, caption: 'Lower BIC is better: it rewards fit and charges for each extra parameter.' });
    el.appendChild(h('div', { class: 'section' }, sectionHead('How the model was chosen'),
      h('div', { class: ['grid', K > 1 ? 'cols-2' : null] },
        K > 1 ? card({ title: 'Switching odds', sub: 'Each row adds up to 100%. The bold diagonal is the chance of staying put.', body: [transTable] }) : null,
        card({ title: 'Number of regimes', sub: 'Models with one to three regimes, each fitted from several starting points.', body: [modelTable] }))));
    if ((r.notes || []).length) el.appendChild(card({ cls: 'mt-16', title: 'Notes', body: [h('ul', { class: 'notes' }, r.notes.map((t) => h('li', { text: t })))] }));
  }

  function stateCard(s, i, K) {
    const ret = s.mean_ann;
    return h('section', { class: 'card', 'aria-labelledby': `regime-${i}-h` },
      h('div', { class: 'card-head' }, h('div', null,
        h('h3', { class: 'card-title', id: `regime-${i}-h` }, h('span', { class: `key-block ${stateClass(i, K)}`, 'aria-hidden': 'true', style: { marginRight: '8px', verticalAlign: '-1px' } }), stateName(s)),
        h('p', { class: 'card-sub', text: `${F.pct(s.share_of_time, 0)} of days, in ${F.plural(s.spells, 'spell')}` }))),
      h('div', { class: 'stats stats-2' },
        stat({ label: 'Volatility', value: F.pct(s.vol_ann, 1), sub: 'a year', plain: true, small: true }),
        stat({ label: 'Average return', value: F.signedPct(ret, 1), sub: 'a year', plain: true, small: true }),
        stat({ label: 'Typical spell', value: days(s.expected_duration_days), sub: typeof s.avg_spell_days === 'number' ? `${days(s.avg_spell_days)} on average so far` : null, plain: true, small: true }),
        stat({ label: 'One-day 99% VaR', value: F.pct(s.var_99_1d, 2), sub: 'within this regime', plain: true, small: true })),
      h('p', { class: 'fine mt-12', text: `Long-run share of time ${F.pct(s.stationary_prob, 0)}. The typical spell is the model's 1 / (1 \u2212 p) for a ${F.pct(1 - 1 / s.expected_duration_days, 0)} chance of staying each day.` }));
  }
}
