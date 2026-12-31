// Execution planner: Almgren–Chriss optimal liquidation schedule, its cost and risk,
// and the efficient frontier against a straight-line (TWAP) schedule.

import { post } from '../api.js';
import {
  h, clear, pageHead, card, button, table, callout, means, stat, asyncPanel, segmented,
  numberField, validateAll, prefs, busy, badge, kv,
} from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';

const URGENCY = { low: 1e-7, medium: 1e-6, high: 1e-5 };

export async function mount(page) {
  const s = { side: 'sell', shares: 200000, price: 50, adv: 2000000, daily_vol: 0.02, spread_bps: 5, days: 2, periods: 20, urgency: 'medium', risk_aversion: 1e-6, eta: null, gamma: null, ...prefs.get('qmd.exec', {}) };
  page.appendChild(pageHead({
    title: 'Execution planner',
    sub: 'How to split a large order over time. Trading fast moves the price against you; trading slowly leaves you exposed to the price drifting. The Almgren–Chriss model finds the best balance for how much risk you will accept.',
    meta: [badge('Example order; inputs are not live market data')],
  }));

  const sideF = segmented({ label: 'Side', value: s.side, cls: 'seg-buy-sell', full: true, options: [{ value: 'buy', label: 'Buy' }, { value: 'sell', label: 'Sell' }] });
  const sharesF = numberField({ label: 'Shares', value: s.shares, min: 1, max: 1e10, integer: true });
  const priceF = numberField({ label: 'Price now', value: s.price, min: 0.0001 });
  const advF = numberField({ label: 'Average daily volume', value: s.adv, min: 1, integer: true, unit: 'shares', hint: 'Shares that trade on a typical day.' });
  const volF = numberField({ label: 'Daily volatility', value: s.daily_vol, percent: true, unit: '%', min: 0.0001, max: 0.5, hint: 'Typical one-day move.' });
  const spreadF = numberField({ label: 'Bid-ask spread', value: s.spread_bps, min: 0, max: 1000, unit: 'bps' });
  const daysF = numberField({ label: 'Trade over', value: s.days, min: 0.05, max: 60, unit: 'days' });
  const periodsF = numberField({ label: 'Slices', value: s.periods, min: 2, max: 500, integer: true, hint: 'Number of equal time slots.' });
  const raF = numberField({ label: 'Risk aversion λ', value: s.urgency === 'custom' ? s.risk_aversion : null, min: 0, max: 1, optional: true, placeholder: 'From urgency', hint: 'Penalty per unit of cost variance. Overrides the urgency choice when set.' });
  const urgF = segmented({
    label: 'Urgency', value: URGENCY[s.urgency] ? s.urgency : 'medium', full: true,
    options: [{ value: 'low', label: 'Patient' }, { value: 'medium', label: 'Balanced' }, { value: 'high', label: 'Urgent' }],
    onChange: () => raF.set(null),
  });
  const urgHint = h('p', { class: 'fine', text: 'Patient trades close to evenly and accepts more price risk. Urgent finishes most of the order early and pays more impact.' });
  const etaF = numberField({ label: 'Temporary impact η', value: s.eta, min: 0, optional: true, placeholder: 'Calibrated', hint: 'Price concession per share traded per unit of time.' });
  const gammaF = numberField({ label: 'Permanent impact γ', value: s.gamma, min: 0, optional: true, placeholder: 'Calibrated', hint: 'Lasting price move per share traded.' });
  const err = h('div');
  const runBtn = button('Plan the order', { kind: 'primary', type: 'submit' });
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const form = h('form', { class: 'card sticky-side', novalidate: true, 'aria-label': 'Order details' },
    h('h2', { class: 'card-title', text: 'Your order' }),
    h('div', { class: 'stack mt-12', style: { gap: '12px' } }, sideF.el,
      h('div', { class: 'form-grid two' }, sharesF.el, priceF.el),
      advF.el, h('div', { class: 'form-grid two' }, volF.el, spreadF.el, daysF.el, periodsF.el), urgF.el, urgHint),
    h('details', { class: 'advanced' }, h('summary', { text: 'Impact model' }),
      h('p', { class: 'fine', text: 'Leave blank to calibrate from the spread and volume: γ = spread / (10% of daily volume), η = spread / (1% of daily volume).' }),
      h('div', { class: 'stack mt-8', style: { gap: '12px' } }, raF.el, etaF.el, gammaF.el)),
    err, h('div', { class: 'form-actions' }, runBtn, statusEl));

  let lastReq = null;
  const panel = asyncPanel({
    statusEl, loadingText: 'Optimising the schedule', errorTitle: 'The plan could not be computed',
    load: (signal) => post('/api/execution/plan', lastReq, { signal }),
    render: (r, el) => render(r, el, lastReq),
  });
  function buildReq() {
    const custom = raF.value();
    return {
      side: sideF.value(), shares: sharesF.value(), price: priceF.value(), adv: advF.value(), daily_vol: volF.value(), spread_bps: spreadF.value(),
      days: daysF.value(), periods: periodsF.value(), risk_aversion: custom !== null && custom !== undefined ? custom : URGENCY[urgF.value()], eta: etaF.value(), gamma: gammaF.value(),
    };
  }
  function submit() {
    clear(err);
    const fields = [sharesF, priceF, advF, volF, spreadF, daysF, periodsF, raF, etaF, gammaF];
    if (!validateAll(fields)) return false;
    lastReq = buildReq();
    prefs.set('qmd.exec', { ...lastReq, urgency: raF.value() !== null && raF.value() !== undefined ? 'custom' : urgF.value() });
    return true;
  }
  form.addEventListener('submit', (e) => { e.preventDefault(); if (submit()) busy(runBtn, () => panel.reload()); });
  page.appendChild(h('div', { class: 'grid cols-side' }, form, panel.el));
  if (submit()) panel.reload();
}

function render(r, el, q) {
  const notional = q.shares * q.price;
  const tw = r.twap || {};
  const sched = r.schedule || {};
  const t = sched.t || [];
  const T = t.length ? t[t.length - 1] : q.days;
  const twapHold = t.map((x) => q.shares * (1 - x / (T || 1)));
  const verb = q.side === 'sell' ? 'sell' : 'buy';
  el.appendChild(card({
    body: [h('div', { class: 'grid cols-2', style: { alignItems: 'center' } },
      h('div', null,
        h('div', { class: 'stat-label', text: 'Expected cost of the plan' }),
        h('div', { class: 'hero-value', text: F.money(r.expected_cost, 0) }),
        h('div', { class: 'stat-sub', text: `${F.num(r.cost_bps, 1)} bps of the ${F.money(notional, 0)} order, give or take ${F.money(r.cost_sd, 0)}` })),
      h('div', { class: 'stack', style: { gap: '6px' } },
        means(`To ${verb} ${F.int(q.shares)} shares over ${F.numFlex(q.days, 2)} ${q.days === 1 ? 'day' : 'days'}, the model expects to lose about `, h('strong', { text: F.money(r.expected_cost, 0) }), ` to the spread and to moving the price.`),
        means(`The uncertainty (one standard deviation) is `, h('strong', { text: F.money(r.cost_sd, 0) }), ': the price can drift while the order is still being worked.'),
        means(compareText(r, tw))))],
  }));
  el.appendChild(h('div', { class: 'stats stats-2' },
    stat({ label: 'Plan cost', value: `${F.num(r.cost_bps, 1)} bps`, sub: `± ${F.money(r.cost_sd, 0)}` }),
    stat({ label: 'Even (TWAP) cost', value: `${F.num(tw.cost_bps, 1)} bps`, sub: `± ${F.money(tw.cost_sd, 0)}` }),
    stat({ label: 'Peak share of volume', value: F.pct(r.max_participation, 1), tone: r.max_participation > 0.1 ? 'bad' : null, means: 'Largest slice as a share of the market volume in that slot.' }),
    stat({ label: 'Half-life', value: r.half_life_periods == null ? 'None' : `${F.num(r.half_life_periods, 1)} slices`, means: r.half_life_periods == null ? 'Even trading has no front-loading.' : 'Almgren and Chriss’s half-life 1/κ: the time scale over which the holdings decay. Shorter means more front-loaded.' })));
  if (r.max_participation > 0.1) {
    el.appendChild(callout('warn', 'The order is large for this market',
      h('p', { text: `At its peak the plan trades ${F.pct(r.max_participation, 0)} of the volume in a slot. Above about 10%, the linear impact model tends to understate costs; consider more days.` })));
  }
  const trajHost = h('div'), frontHost = h('div');
  el.appendChild(card({ title: 'Shares left to trade', sub: 'The optimal plan front-loads to cut exposure to price moves. More urgency, more front-loading.', body: [trajHost] }));
  lineChart(trajHost, {
    xType: 'number', x: t, height: 280, includeZero: true, xFormat: (v) => `${F.numFlex(v, 2)} d`, tipX: (v) => `Day ${F.numFlex(v, 2)}`, yFormat: (v) => F.compact(v),
    series: [
      { name: 'Optimal plan', y: sched.holdings, cls: 'c-own', fmt: (v) => `${F.int(v)} shares` },
      { name: 'Even (TWAP)', y: twapHold, cls: 'c-other', dash: true, fmt: (v) => `${F.int(v)} shares` },
    ],
    ariaLabel: 'Shares remaining over time', xLabel: 'Days from start',
  });
  // Frontier: cost_sd on x, expected cost on y.
  const fr = (r.frontier || []).slice().sort((a, b) => a.cost_sd - b.cost_sd);
  el.appendChild(card({ title: 'Cost against risk', sub: 'Each point on the curve is the best plan for one level of urgency. Nothing below the curve is possible; above it is wasteful.', body: [frontHost] }));
  lineChart(frontHost, {
    xType: 'number', x: fr.map((p) => p.cost_sd), height: 280, xFormat: (v) => F.compact(v), yFormat: (v) => F.compact(v), tipX: (v) => `Uncertainty ± ${F.money(v, 0)}`,
    series: [{ name: 'Efficient frontier', y: fr.map((p) => p.expected_cost), cls: 'c-s1', fmt: (v) => `Expected ${F.money(v, 0)}` }],
    points: [
      { name: 'This plan', cls: 'c-own', r: 6, data: [{ x: r.cost_sd, y: r.expected_cost, tip: ['This plan', `Expected ${F.money(r.expected_cost, 0)}`, `± ${F.money(r.cost_sd, 0)}`] }] },
      { name: 'Even (TWAP)', cls: 'c-s2', r: 6, data: [{ x: tw.cost_sd, y: tw.expected_cost, tip: ['Even (TWAP)', `Expected ${F.money(tw.expected_cost, 0)}`, `± ${F.money(tw.cost_sd, 0)}`] }] },
    ],
    xPad: 0.04, xLabel: 'Uncertainty of cost (one standard deviation)', ariaLabel: 'Efficient frontier of expected cost against cost uncertainty',
  });
  const hold = sched.holdings || [];
  const slices = t.slice(1).map((day, i) => ({ i, day, shares: Math.abs((hold[i] ?? 0) - (hold[i + 1] ?? 0)), left: hold[i + 1] }));
  const p = r.params || {};
  el.appendChild(h('div', { class: 'stack' },
    card({
      title: 'Slices', sub: `${F.plural(slices.length, 'slice')} of ${F.numFlex((T || q.days) / Math.max(1, slices.length), 3)} days each.`,
      body: [h('div', { class: 'scroll-y', tabindex: '0', role: 'region', 'aria-label': 'Slices table' }, table([
        { key: 'i', label: 'Slice', num: true, format: (v) => F.int(v + 1) },
        { key: 'day', label: 'Ends day', num: true, format: (v) => F.numFlex(v, 2) },
        { key: 'shares', label: verb === 'sell' ? 'Sell' : 'Buy', num: true, format: (v) => F.int(v) },
        { key: 'left', label: 'Left after', num: true, format: (v) => F.int(v) },
        { key: 'share', label: 'Share of order', num: true, render: (x) => F.pct(x.shares / (q.shares || 1), 1) },
      ], slices, { compact: true }))],
    }),
    card({
      title: 'Model parameters', body: [kv([
        ['Half spread ε', F.num(p.epsilon, 4)],
        ['Temporary impact η', sci(p.eta)],
        ['Permanent impact γ', sci(p.gamma)],
        ['Price volatility σ (per day)', F.num(p.sigma, 3)],
        ['Urgency κ (per day)', F.num(p.kappa, 3)],
        ['Risk aversion λ', sci(q.risk_aversion)],
      ]), h('p', { class: 'fine mt-12', text: 'Expected cost = ε·X + ½γX² + η/τ·Σn², variance = σ²·τ·Σx². κ = √(λσ²/η̃) sets how fast holdings decay: x(t) = X·sinh(κ(T−t))/sinh(κT).' }),
      ...(r.notes || []).map((n) => h('p', { class: 'fine', text: n }))],
    })));
}

function compareText(r, tw) {
  const extra = r.expected_cost - tw.expected_cost;
  const cut = tw.cost_sd - r.cost_sd;
  const tiny = Math.max(1, 0.005 * Math.abs(tw.expected_cost || 0));
  if (Math.abs(extra) < tiny && Math.abs(cut) < tiny) return 'This is essentially trading evenly (TWAP): at this urgency, spreading the order out is already the best balance.';
  if (extra >= 0) return `Compared with trading evenly (TWAP), the plan accepts about ${F.money(extra, 0)} more expected cost to cut the uncertainty by ${F.money(Math.max(0, cut), 0)}.`;
  return `Compared with trading evenly (TWAP), the plan saves about ${F.money(-extra, 0)} in expected cost and accepts ${F.money(Math.max(0, -cut), 0)} more uncertainty.`;
}

function sci(v) {
  if (typeof v !== 'number' || !Number.isFinite(v)) return F.NA;
  if (v === 0) return '0';
  const e = Math.floor(Math.log10(Math.abs(v)));
  if (e >= -2 && e < 4) return F.numFlex(v, 4);
  return `${F.num(v / 10 ** e, 2)} × 10${sup(e)}`;
}
function sup(n) { const m = { '-': '⁻', 0: '⁰', 1: '¹', 2: '²', 3: '³', 4: '⁴', 5: '⁵', 6: '⁶', 7: '⁷', 8: '⁸', 9: '⁹' }; return String(n).split('').map((c) => m[c] || c).join(''); }
