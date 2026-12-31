// Goal planner: Monte Carlo projection of a savings plan with an optional withdrawal phase.

import { post } from '../api.js';
import {
  h, clear, pageHead, card, button, callout, means, stat, asyncPanel, segmented, selectField,
  numberField, toggleSwitch, checkbox, validateAll, prefs, busy, status,
} from '../ui.js';
import { lineChart, histogram } from '../charts.js';
import * as F from '../fmt.js';
import { metaFor } from './common.js';

export const portfolioAware = true;

const DEFAULTS = {
  initial: 50000, monthly: 1000, growth: 0.02, years: 30, inflation: 0.025, fee: 0.005, target: 1000000,
  wd: false, wdStart: 25, wdMonthly: 3000, wdInfl: true, model: 'bootstrap', ret: 0.07, vol: 0.15, dof: 5, paths: 5000,
};

export async function mount(page, ctx) {
  const { store } = ctx;
  const p = store.active();
  page.appendChild(pageHead({
    title: 'Goal planner',
    sub: 'Thousands of possible futures for a savings plan, so you can see the range of outcomes and your chance of reaching a target, not a single guess.',
    meta: metaFor(ctx, { datasetId: p ? p.dataset : null, portfolio: p }),
  }));
  const s = { ...DEFAULTS, ...prefs.get('qmd.plan', {}) };
  if (!p && s.model === 'bootstrap') s.model = 'parametric';

  const initialF = numberField({ label: 'Starting amount', value: s.initial, min: 0, max: 1e10 });
  const monthlyF = numberField({ label: 'Monthly contribution', value: s.monthly, min: 0, max: 1e8 });
  const growthF = numberField({ label: 'Contribution growth', value: s.growth, percent: true, unit: '% / yr', min: -0.2, max: 0.3, hint: 'How much you raise the monthly amount each year.' });
  const yearsF = numberField({ label: 'Years', value: s.years, min: 1, max: 60, integer: true });
  const inflF = numberField({ label: 'Inflation', value: s.inflation, percent: true, unit: '% / yr', min: -0.05, max: 0.2 });
  const feeF = numberField({ label: 'Annual fees', value: s.fee, percent: true, unit: '% / yr', min: 0, max: 0.05, hint: 'Fund charges and advice fees, taken monthly.' });
  const targetF = numberField({ label: 'Target at the end', value: s.target, min: 0, max: 1e12, hint: 'In future money, before adjusting for inflation.' });

  const wdToggle = toggleSwitch({ label: 'Withdraw money later', hint: 'For example, in retirement.', checked: s.wd, onChange: () => { wdBox.hidden = !wdToggle.value(); } });
  const wdStartF = numberField({ label: 'Start withdrawing in year', value: s.wdStart, min: 0, max: 60, integer: true });
  const wdMonthlyF = numberField({ label: 'Monthly withdrawal', value: s.wdMonthly, min: 0, max: 1e8 });
  const wdInflF = checkbox({ label: 'Raise it with inflation', checked: s.wdInfl });
  const wdBox = h('div', { class: 'form-grid two' }, wdStartF.el, wdMonthlyF.el, h('div', { class: 'field-wide' }, wdInflF.el));
  wdBox.hidden = !s.wd;

  const modelF = segmented({
    label: 'Return model', value: s.model, full: true,
    options: [{ value: 'bootstrap', label: 'Portfolio history', disabled: !p }, { value: 'parametric', label: 'Assumed return' }],
    onChange: () => syncModel(),
  });
  const retF = numberField({ label: 'Expected return', value: s.ret, percent: true, unit: '% / yr', min: -0.2, max: 0.3 });
  const volF = numberField({ label: 'Volatility', value: s.vol, percent: true, unit: '% / yr', min: 0.001, max: 1 });
  const dofF = numberField({ label: 'Tail heaviness (dof)', value: s.dof, min: 2.1, max: 100, hint: 'Student-t degrees of freedom. Lower means more extreme months; 30 or more is close to normal.' });
  const paramBox = h('div', { class: 'form-grid two' }, retF.el, volF.el, h('div', { class: 'field-wide' }, dofF.el));
  const bootNote = h('p', { class: 'fine', text: p ? `Resamples blocks of monthly returns from the ${p.name}, which keeps calm and turbulent stretches together.` : '' });
  function syncModel() { const boot = modelF.value() === 'bootstrap'; paramBox.hidden = boot; bootNote.hidden = !boot; }
  syncModel();
  const pathsF = selectField({ label: 'Simulated futures', value: s.paths, options: [1000, 5000, 10000, 20000].map((v) => ({ value: v, label: F.int(v) })), hint: 'More paths give steadier percentages and take longer.' });

  const runBtn = button('Run projection', { kind: 'primary', type: 'submit' });
  const formErr = h('div');
  const form = h('form', { class: 'card sticky-side', novalidate: true, 'aria-label': 'Plan inputs' },
    h('h2', { class: 'card-title', text: 'Your plan' }),
    h('div', { class: 'form-grid two mt-12' }, initialF.el, monthlyF.el, growthF.el, yearsF.el, inflF.el, feeF.el, h('div', { class: 'field-wide' }, targetF.el)),
    h('hr', { class: 'divider' }), wdToggle.el, wdBox,
    h('hr', { class: 'divider' }), modelF.el, h('div', { class: 'mt-12' }, bootNote, paramBox),
    h('div', { class: 'mt-12' }, pathsF.el),
    formErr,
    h('div', { class: 'form-actions' }, runBtn));

  function collect() {
    const wd = wdToggle.value();
    return {
      initial: initialF.value(), monthly: monthlyF.value(), growth: growthF.value(), years: yearsF.value(), inflation: inflF.value(),
      fee: feeF.value(), target: targetF.value(), wd, wdStart: wdStartF.value(), wdMonthly: wdMonthlyF.value(), wdInfl: wdInflF.value(),
      model: modelF.value(), ret: retF.value(), vol: volF.value(), dof: dofF.value(), paths: Number(pathsF.value()),
    };
  }
  function body(v) {
    const b = {
      initial: v.initial, monthly_contribution: v.monthly, contribution_growth: v.growth, years: v.years, inflation: v.inflation,
      fee_bps: Math.round(v.fee * 1e4 * 100) / 100, target: v.target, paths: v.paths, seed: 7,
      model: v.model === 'bootstrap' ? { type: 'bootstrap', portfolio: p.id, block_months: 6 } : { type: 'parametric', annual_return: v.ret, annual_vol: v.vol, dof: v.dof },
    };
    if (v.wd) b.withdrawal = { start_year: v.wdStart, monthly: v.wdMonthly, inflation_adjusted: v.wdInfl };
    return b;
  }
  function valid() {
    clear(formErr);
    const fields = [initialF, monthlyF, growthF, yearsF, inflF, feeF, targetF];
    if (wdToggle.value()) fields.push(wdStartF, wdMonthlyF);
    if (modelF.value() === 'parametric') fields.push(retF, volF, dofF);
    if (!validateAll(fields)) return false;
    const v = collect();
    if (v.wd && v.wdStart >= v.years) {
      wdStartF.setError(`Withdrawals must start before year ${v.years}, the end of the plan.`);
      wdStartF.input.focus();
      return false;
    }
    if (v.initial === 0 && v.monthly === 0) {
      formErr.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'Nothing to grow', h('p', { text: 'Enter a starting amount or a monthly contribution.' }))));
      return false;
    }
    return true;
  }

  let last = collect();
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const panel = asyncPanel({
    statusEl, loadingText: `Simulating ${F.int(last.paths)} futures`, errorTitle: 'The projection could not be run',
    load: (signal) => post('/api/plan', body(last), { signal }),
    render: (r, el) => render(r, el, last),
  });
  form.addEventListener('submit', (e) => {
    e.preventDefault();
    if (!valid()) return;
    last = collect();
    prefs.set('qmd.plan', last);
    busy(runBtn, () => panel.reload());
  });
  page.appendChild(h('div', { class: 'grid cols-side' }, form, h('div', { class: 'stack' }, statusEl, panel.el)));
  if (valid()) panel.reload();

  let view = 'nominal';
  function render(r, el, v) {
    const hasTarget = typeof r.target_probability === 'number' && v.target > 0;
    const prob = r.target_probability;
    const tone = !hasTarget ? null : prob >= 0.75 ? 'good' : prob >= 0.4 ? 'warn' : 'bad';
    const word = !hasTarget ? '' : prob >= 0.75 ? 'Likely' : prob >= 0.4 ? 'Uncertain' : 'Unlikely';
    el.appendChild(card({
      body: [h('div', { class: 'grid cols-2', style: { alignItems: 'center' } },
        h('div', null,
          h('div', { class: 'stat-label', text: hasTarget ? `Chance of reaching ${F.money(v.target, 0)}` : 'Median outcome' }),
          h('div', { class: 'hero-value', text: hasTarget ? F.pct(prob, 0) : F.money(r.median_final, 0) }),
          hasTarget ? h('div', { class: 'mt-8' }, status(tone, word)) : null),
        h('div', { class: 'stack', style: { gap: '8px' } },
          hasTarget ? means(`In ${F.pct(prob, 0)} of ${F.int(v.paths)} simulated futures the plan ends at or above `, h('strong', { text: F.money(v.target, 0) }), ` after ${F.plural(v.years, 'year')}.`) : null,
          v.wd ? means(`It runs out of money in `, h('strong', { text: F.pct(r.depletion_probability, 1) }), ' of futures.') : null,
          means('Half of the futures end above ', h('strong', { text: F.money(r.median_final, 0) }), `, which is about ${F.money(r.median_final_real, 0)} in today's money after ${F.pct(v.inflation, 1)} inflation.`)))],
    }));
    el.appendChild(h('div', { class: 'stats stats-tight' },
      stat({ label: 'Median at the end', value: F.compact(r.median_final), sub: `${F.compact(r.median_final_real)} in today's money` }),
      stat({ label: 'Average at the end', value: F.compact(r.mean_final), means: 'Pulled up by a few very good futures, so above the median.' }),
      stat({ label: 'You pay in', value: F.compact(r.total_contributed), means: 'Starting amount plus all contributions.' }),
      v.wd ? stat({ label: 'Runs out of money', value: F.pct(r.depletion_probability, 1), tone: r.depletion_probability > 0.1 ? 'bad' : null }) : null));

    // Fan chart
    const fanHost = h('div');
    const viewSeg = segmented({ label: 'Show values', hideLabel: true, small: true, value: view, options: [{ value: 'nominal', label: 'Future money' }, { value: 'real', label: 'Today\'s money' }], onChange: (x) => { view = x; drawFan(); } });
    el.appendChild(card({ title: 'Range of outcomes', sub: 'The dark band holds the middle half of futures, the light band nine in ten.', actions: [viewSeg.el], body: [fanHost] }));
    const months = r.months || [];
    const yearsX = months.map((m) => m / 12);
    const paidIn = months.map((m) => {
      let tot = v.initial;
      for (let k = 1; k <= m; k++) {
        const yr = Math.floor((k - 1) / 12);
        if (v.wd && k - 1 >= v.wdStart * 12) break;
        tot += v.monthly * Math.pow(1 + v.growth, yr);
      }
      return tot;
    });
    function drawFan() {
      clear(fanHost);
      const d = r[view] || {};
      const defl = (arr) => (view === 'real' ? arr.map((x, i) => x / Math.pow(1 + v.inflation, months[i] / 12)) : arr);
      lineChart(fanHost, {
        xType: 'number', x: yearsX, height: 320, xFormat: (x) => `Year ${F.int(x)}`, tipX: (x) => `Year ${F.num(x, x % 1 ? 1 : 0)}`,
        yFormat: (y) => F.compact(y), includeZero: true, xLabel: 'Years from now',
        bands: [
          { name: '5th to 95th percentile', lo: d.p5, hi: d.p95, cls: 'c-s1', opacity: 0.14, fmt: (y) => F.compact(y) },
          { name: '25th to 75th percentile', lo: d.p25, hi: d.p75, cls: 'c-s1', opacity: 0.28, fmt: (y) => F.compact(y) },
        ],
        series: [
          { name: 'Median', y: d.p50, cls: 'c-own', fmt: (y) => F.money(y, 0) },
          { name: 'Paid in', y: defl(paidIn), cls: 'c-other', dash: true, thin: true, fmt: (y) => F.money(y, 0) },
        ],
        hlines: v.target > 0 && view === 'nominal' ? [{ y: v.target, label: `Target ${F.compact(v.target)}`, inDomain: false }] : [],
        vlines: v.wd ? [{ x: v.wdStart, label: 'Withdrawals start' }] : [],
        ariaLabel: 'Percentile fan of projected wealth', toggle: false,
      });
    }
    drawFan();

    // Histogram + fee drag + withdrawal
    const histHost = h('div');
    const fd = r.fee_drag || {};
    const sw = r.sustainable_withdrawal;
    el.appendChild(h('div', { class: 'grid cols-2' },
      card({ title: 'Where the plan ends', sub: 'Share of futures by final amount.', body: [histHost] }),
      h('div', { class: 'stack' },
        card({
          title: 'What fees cost', body: [
            h('div', { class: 'stat-value', text: F.money(fd.cost, 0) }),
            means(`Fees of ${F.pct(v.fee, 2)} a year shrink the median outcome from ${F.money(fd.median_final_without_fees, 0)} to ${F.money(r.median_final, 0)}, `,
              h('strong', { text: `${F.pct(fd.median_final_without_fees ? fd.cost / fd.median_final_without_fees : null, 0)} less` }), '. Fees compound just like returns.')],
        }),
        card({
          title: 'Sustainable withdrawal', body: sw ? [
            h('div', { class: 'stat-value', text: `${F.money(sw.monthly, 0)} a month` }),
            means(`From year ${F.int(v.wdStart)}, the largest monthly withdrawal${v.wdInfl ? ', raised with inflation,' : ''} that still lasts to year ${F.int(v.years)} in ${F.pct(sw.success, 0)} of futures. You planned ${F.money(v.wdMonthly, 0)}.`),
            sw.monthly < v.wdMonthly ? callout('warn', 'Your planned withdrawal is above this level', h('p', { text: 'Consider contributing more, retiring later or withdrawing less.' })) : callout('good', 'Your planned withdrawal is within this level'),
          ] : [means('Turn on "Withdraw money later" to find the monthly amount you could take out with 90% confidence.')],
        }),
        card({
          title: 'Model', body: [
            means(r.model && r.model.type === 'bootstrap'
              ? `Historical resampling of the ${p ? p.name : 'portfolio'}: about ${F.pct(r.model.annual_return)} a year with ${F.pct(r.model.annual_vol)} volatility before fees.`
              : `Student-t monthly returns with ${F.pct(r.model && r.model.annual_return)} a year and ${F.pct(r.model && r.model.annual_vol)} volatility before fees.`),
            h('p', { class: 'fine mt-8', text: 'Past returns do not guarantee future ones. Treat the bands as a range of plausible outcomes, not a forecast.' }),
            (r.notes || []).length ? h('ul', { class: 'notes mt-8' }, r.notes.map((n) => h('li', { text: n }))) : null],
        }))));
    const hg = r.final_histogram || { edges: [], counts: [] };
    if (hg.counts && hg.counts.length) {
      histogram(histHost, {
        edges: hg.edges, counts: hg.counts, height: 260, xFormat: (x) => F.compact(x), ariaLabel: 'Distribution of final wealth',
        barCls: v.target > 0 ? (lo) => (lo >= v.target ? 'c-own' : 'c-s1') : null,
        markers: [{ x: r.median_final, label: 'Median' }, ...(v.target > 0 ? [{ x: v.target, label: 'Target' }] : [])],
        unit: 'Share of futures',
      });
      if (v.target > 0) histHost.appendChild(h('div', { class: 'chart-legend mt-8' }, h('span', { class: 'legend-item static' }, h('span', { class: 'key-block c-own' }), 'At or above target'), h('span', { class: 'legend-item static' }, h('span', { class: 'key-block c-s1' }), 'Below target')));
    }
  }
}
