// Options lab: a pricer with Greeks and implied volatility, a multi-leg strategy builder,
// and an SVI smile fitter.

import { post, errorMessage, isAbort } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, icon, table, status, callout, means, stat, segmented, selectField,
  numberField, validateAll, prefs, debounce, tabs, loadingState, errorState, busy, badge, kv,
} from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';

const TABS = [
  { id: 'pricer', label: 'Pricer', href: '#/options' },
  { id: 'strategy', label: 'Strategy builder', href: '#/options/strategy' },
  { id: 'smile', label: 'Smile fitter', href: '#/options/smile' },
];

export async function mount(page, ctx) {
  const tab = TABS.some((t) => t.id === ctx.params[0]) ? ctx.params[0] : 'pricer';
  page.appendChild(pageHead({
    title: 'Options lab',
    sub: 'Price an option and read its sensitivities, build a multi-leg position and see how it pays off, or fit a volatility smile to quotes.',
    meta: [badge('Inputs are examples you can change; no market data is used')],
  }));
  page.appendChild(tabs(TABS, tab));
  const body = h('div', { role: 'tabpanel', 'aria-labelledby': 'tab-' + tab });
  page.appendChild(body);
  if (tab === 'pricer') pricer(body, ctx);
  else if (tab === 'strategy') strategy(body, ctx);
  else smile(body, ctx);
}

/** Validates every field (showing each error) without moving focus. */
function allValid(fields) { return fields.map((f) => f.validate()).every((m) => !m); }

/** Runs `fn` after input settles; cancels superseded requests; shows loading/error in `host`. */
function liveRunner(host, statusEl, fn, render) {
  let ctrl = null;
  let seq = 0;
  let has = false;
  const run = async () => {
    const my = ++seq;
    if (ctrl) ctrl.abort();
    ctrl = new AbortController();
    if (has) { host.classList.add('is-stale'); replace(statusEl, h('span', { class: 'spinner', 'aria-hidden': 'true' }), 'Updating'); } else replace(host, loadingState('Computing', true));
    try {
      const r = await fn(ctrl.signal);
      if (my !== seq) return;
      host.classList.remove('is-stale');
      clear(statusEl);
      clear(host);
      render(r, host);
      has = true;
    } catch (e) {
      if (isAbort(e) || my !== seq) return;
      host.classList.remove('is-stale');
      clear(statusEl);
      has = false;
      replace(host, errorState(e, run, 'This could not be computed'));
    }
  };
  return run;
}

/* ================================================================== Pricer */
const GREEKS = [
  ['delta', 'Delta', (g) => `If the underlying rises 1.00, the option moves about ${F.signedNum(g, 2)}.`],
  ['gamma', 'Gamma', (g) => `Delta changes by about ${F.num(g, 4)} for each 1.00 move in the underlying.`],
  ['vega', 'Vega', (g) => `One volatility point higher (say 20% to 21%) adds about ${F.num(g, 3)}.`],
  ['theta', 'Theta', (g) => `One calendar day passing changes the price by about ${F.signedNum(g, 3)}.`],
  ['rho', 'Rho', (g) => `A 1 point rise in interest rates changes the price by about ${F.signedNum(g, 3)}.`],
  ['vanna', 'Vanna', () => 'How delta shifts when volatility changes.'],
  ['volga', 'Volga', () => 'How vega shifts when volatility changes.'],
];

function pricer(root, ctx) {
  const s = { type: 'call', style: 'european', model: 'black_scholes', spot: 100, strike: 105, days: 30, vol: 0.25, rate: 0.04, dividend: 0, v0: 0.04, kappa: 2, theta: 0.04, sigma: 0.5, rho: -0.7, ...prefs.get('qmd.pricer', {}) };
  const onChange = () => { sync(); schedule(); };
  const typeF = segmented({ label: 'Type', value: s.type, full: true, options: [{ value: 'call', label: 'Call' }, { value: 'put', label: 'Put' }], onChange });
  const styleF = segmented({ label: 'Exercise', value: s.style, full: true, options: [{ value: 'european', label: 'European' }, { value: 'american', label: 'American' }], onChange });
  const modelF = segmented({ label: 'Model', value: s.model, full: true, options: [{ value: 'black_scholes', label: 'Black–Scholes' }, { value: 'heston', label: 'Heston' }], onChange });
  const spotF = numberField({ label: 'Underlying price', value: s.spot, min: 0.0001, onInput: onChange });
  const strikeF = numberField({ label: 'Strike', value: s.strike, min: 0.0001, onInput: onChange });
  const daysF = numberField({ label: 'Days to expiry', value: s.days, min: 1, max: 3650, unit: 'days', onInput: onChange });
  const volF = numberField({ label: 'Volatility', value: s.vol, percent: true, unit: '%', min: 0.001, max: 5, onInput: onChange });
  const rateF = numberField({ label: 'Interest rate', value: s.rate, percent: true, unit: '%', min: -0.1, max: 0.5, onInput: onChange });
  const divF = numberField({ label: 'Dividend yield', value: s.dividend, percent: true, unit: '%', min: 0, max: 0.5, onInput: onChange });
  const v0F = numberField({ label: 'Initial variance v0', value: s.v0, min: 0.0001, max: 4, onInput: onChange, hint: '0.04 is 20% volatility.' });
  const kappaF = numberField({ label: 'Mean reversion κ', value: s.kappa, min: 0.001, max: 50, onInput: onChange });
  const thetaF = numberField({ label: 'Long-run variance θ', value: s.theta, min: 0.0001, max: 4, onInput: onChange });
  const sigmaF = numberField({ label: 'Vol of variance σ', value: s.sigma, min: 0.001, max: 5, onInput: onChange });
  const rhoF = numberField({ label: 'Correlation ρ', value: s.rho, min: -0.999, max: 0.999, onInput: onChange, hint: 'Negative values give the usual equity skew.' });
  const hestonBox = h('div', null, h('hr', { class: 'divider' }), h('h3', { class: 'field-label', style: { marginBottom: '10px' }, text: 'Heston parameters' }),
    h('div', { class: 'form-grid two' }, v0F.el, kappaF.el, thetaF.el, sigmaF.el, h('div', { class: 'field-wide' }, rhoF.el)),
    h('p', { class: 'fine mt-8', text: 'Heston replaces the single volatility with a variance that moves randomly. Feller condition 2κθ > σ² keeps the variance away from zero.' }));
  const fellerEl = h('div', { class: 'mt-8' });
  hestonBox.appendChild(fellerEl);
  function sync() {
    const american = styleF.value() === 'american';
    modelF.setDisabled('heston', american);
    if (american && modelF.value() === 'heston') modelF.set('black_scholes');
    const heston = modelF.value() === 'heston';
    styleF.setDisabled('american', heston);
    hestonBox.hidden = !heston;
    volF.input.disabled = heston;
    const k = kappaF.value(), t = thetaF.value(), sg = sigmaF.value();
    replace(fellerEl, Number.isFinite(k) && Number.isFinite(t) && Number.isFinite(sg) && k !== null
      ? (2 * k * t > sg * sg ? status('good', 'Feller condition holds') : status('warn', 'Feller condition fails: variance can touch zero')) : null);
  }
  const fields = () => [spotF, strikeF, daysF, ...(modelF.value() === 'heston' ? [v0F, kappaF, thetaF, sigmaF, rhoF] : [volF]), rateF, divF];
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const out = h('div', { class: 'async-panel' });
  const req = () => {
    const b = { type: typeF.value(), style: styleF.value(), model: modelF.value(), spot: spotF.value(), strike: strikeF.value(), days: daysF.value(), rate: rateF.value(), dividend: divF.value(), vol: volF.value() };
    if (b.model === 'heston') b.heston = { v0: v0F.value(), kappa: kappaF.value(), theta: thetaF.value(), sigma: sigmaF.value(), rho: rhoF.value() };
    return b;
  };
  const run = liveRunner(out, statusEl, (signal) => {
    const b = req();
    prefs.set('qmd.pricer', { ...b, ...(b.heston || {}), heston: undefined });
    return post('/api/options/price', b, { signal });
  }, renderPrice);
  const schedule = debounce(() => { if (allValid(fields())) run(); }, 300);

  // Implied volatility solver
  const mktF = numberField({ label: 'Market price of the option', value: 3.0, min: 0.0001 });
  const ivOut = h('div', { 'aria-live': 'polite', class: 'mt-12' });
  const ivBtn = button('Solve', { type: 'submit' });
  const ivForm = h('form', { novalidate: true },
    h('div', { style: { display: 'grid', gridTemplateColumns: 'minmax(0, 1fr) auto', gap: '8px', alignItems: 'end' } }, mktF.el, ivBtn), ivOut);
  ivForm.addEventListener('submit', async (e) => {
    e.preventDefault();
    if (!validateAll([mktF, spotF, strikeF, daysF, rateF, divF])) return;
    await busy(ivBtn, async () => {
      try {
        const r = await post('/api/options/implied_vol', { type: typeF.value(), price: mktF.value(), spot: spotF.value(), strike: strikeF.value(), days: daysF.value(), rate: rateF.value(), dividend: divF.value() });
        replace(ivOut, h('div', { class: 'row-between' },
          h('div', null, h('div', { class: 'stat-label', text: 'Implied volatility' }), h('div', { class: 'stat-value', text: F.pct(r.implied_vol, 2) })),
          button('Use in pricer', { onClick: () => { modelF.set('black_scholes'); volF.set(r.implied_vol); sync(); run(); } })),
        means(`The Black–Scholes volatility that reproduces a price of ${F.price(mktF.value())} for this ${typeF.value()}.`));
      } catch (err) {
        replace(ivOut, callout('bad', 'No volatility fits that price', h('p', { text: errorMessage(err) })));
      }
    });
  });

  root.appendChild(h('div', { class: 'grid cols-side' },
    h('div', { class: 'stack' },
      card({ title: 'Contract', body: [h('div', { class: 'stack', style: { gap: '12px' } }, typeF.el, styleF.el, modelF.el,
        h('div', { class: 'form-grid two' }, spotF.el, strikeF.el, daysF.el, volF.el, rateF.el, divF.el), hestonBox)] }),
      card({ title: 'Implied volatility', sub: 'Find the volatility that matches a quoted price, using the contract above.', body: [ivForm] })),
    h('div', { class: 'stack' }, statusEl, out)));
  sync();
  run();

  function renderPrice(r, host) {
    const b = req();
    const isCall = b.type === 'call';
    host.appendChild(card({
      body: [h('div', { class: 'grid cols-2', style: { alignItems: 'center' } },
        h('div', null,
          h('div', { class: 'stat-label', text: `${b.style === 'american' ? 'American' : 'European'} ${b.type}, ${r.model === 'heston' ? 'Heston' : b.style === 'american' ? 'Leisen–Reimer tree' : 'Black–Scholes'}` }),
          h('div', { class: 'hero-value', text: F.price(r.price, r.price < 1 ? 4 : 2) }),
          h('p', { class: 'fine mt-8', text: `Per unit of the underlying. One contract of 100 costs ${F.money(r.price * 100)}.` })),
        h('div', { class: 'stack', style: { gap: '6px' } },
          means(`Intrinsic value ${F.price(r.intrinsic)} plus time value ${F.price(r.time_value)}.`),
          r.early_exercise_premium !== null && r.early_exercise_premium !== undefined ? means(`The right to exercise early adds `, h('strong', { text: F.price(r.early_exercise_premium, 4) }), ' over the European price.') : null,
          means(`It finishes in the money with a probability of `, h('strong', { text: F.pct(r.prob_itm, 1) }), ' under risk-neutral pricing.'),
          means(`At expiry the buyer breaks even if the underlying is ${isCall ? 'above' : 'below'} `, h('strong', { text: F.price(r.breakeven) }), '.'),
          r.model === 'heston' && typeof r.implied_vol === 'number' ? means(`Equivalent Black–Scholes volatility: ${F.pct(r.implied_vol, 2)}.`) : null))],
    }));
    host.appendChild(h('div', { class: 'stats stats-tight' },
      stat({ label: 'Probability in the money', value: F.pct(r.prob_itm, 1), plain: true }),
      stat({ label: 'Breakeven at expiry', value: F.price(r.breakeven), plain: true }),
      stat({ label: 'Time value', value: F.price(r.time_value), plain: true, means: 'The part of the price that decays to zero by expiry.' })));
    const g = r.greeks || {};
    host.appendChild(card({
      title: 'Greeks', sub: r.model === 'heston' ? 'Computed by bumping each input and repricing.' : 'Sensitivities of the price to each input, per unit of the underlying.',
      body: [table([
        { key: 'name', label: 'Greek', render: (x) => h('span', { class: 'greek-name', text: x.name }) },
        { key: 'value', label: 'Value', num: true, render: (x) => F.num(x.value, Math.abs(x.value) < 0.1 ? 4 : 3) },
        { key: 'means', label: 'What it means', render: (x) => h('span', { class: 'muted', text: x.means }) },
      ], GREEKS.filter(([k]) => typeof g[k] === 'number').map(([k, name, m]) => ({ name, value: g[k], means: m(g[k]) })), { compact: true })],
    }));
  }
}

/* ================================================================== Strategy builder */
const PRESETS = {
  long_call: { label: 'Long call', legs: (S) => [leg('call', 'long', 1, rnd(S))] },
  covered_call: { label: 'Covered call', legs: (S) => [leg('stock', 'long', 1), leg('call', 'short', 1, rnd(S * 1.05))] },
  protective_put: { label: 'Protective put', legs: (S) => [leg('stock', 'long', 1), leg('put', 'long', 1, rnd(S * 0.95))] },
  bull_call: { label: 'Bull call spread', legs: (S) => [leg('call', 'long', 1, rnd(S)), leg('call', 'short', 1, rnd(S * 1.1))] },
  bear_put: { label: 'Bear put spread', legs: (S) => [leg('put', 'long', 1, rnd(S)), leg('put', 'short', 1, rnd(S * 0.9))] },
  straddle: { label: 'Straddle', legs: (S) => [leg('call', 'long', 1, rnd(S)), leg('put', 'long', 1, rnd(S))] },
  strangle: { label: 'Strangle', legs: (S) => [leg('put', 'long', 1, rnd(S * 0.92)), leg('call', 'long', 1, rnd(S * 1.08))] },
  iron_condor: { label: 'Iron condor', legs: (S) => [leg('put', 'long', 1, rnd(S * 0.85)), leg('put', 'short', 1, rnd(S * 0.92)), leg('call', 'short', 1, rnd(S * 1.08)), leg('call', 'long', 1, rnd(S * 1.15))] },
  butterfly: { label: 'Butterfly', legs: (S) => [leg('call', 'long', 1, rnd(S * 0.95)), leg('call', 'short', 2, rnd(S)), leg('call', 'long', 1, rnd(S * 1.05))] },
};
function rnd(x) { const step = x >= 200 ? 5 : x >= 50 ? 1 : 0.5; return Math.round(x / step) * step; }
function leg(instrument, side, quantity, strike, days = 30) { return { instrument, side, quantity, strike: instrument === 'stock' ? null : strike, days: instrument === 'stock' ? null : days, premium: null, vol: null }; }

function strategy(root) {
  const saved = prefs.get('qmd.strategy', null);
  const g = { spot: 100, vol: 0.25, rate: 0.04, dividend: 0, multiplier: 100, eval_days: 0, prob_model: 'lognormal', dof: 4, preset: 'bull_call', ...(saved || {}) };
  let legs = saved && Array.isArray(saved.legs) && saved.legs.length ? saved.legs : PRESETS[g.preset].legs(g.spot);
  const onChange = () => schedule();
  const spotF = numberField({ label: 'Underlying price', value: g.spot, min: 0.0001, onInput: onChange });
  const volF = numberField({ label: 'Volatility', value: g.vol, percent: true, unit: '%', min: 0.001, max: 5, onInput: onChange });
  const rateF = numberField({ label: 'Interest rate', value: g.rate, percent: true, unit: '%', min: -0.1, max: 0.5, onInput: onChange });
  const divF = numberField({ label: 'Dividend yield', value: g.dividend, percent: true, unit: '%', min: 0, max: 0.5, onInput: onChange });
  const multF = numberField({ label: 'Contract size', value: g.multiplier, min: 1, max: 100000, integer: true, onInput: onChange, hint: 'Units of the underlying per contract.' });
  const evalF = numberField({ label: 'Evaluate at day', value: g.eval_days, min: 0, max: 3650, integer: true, onInput: onChange, hint: '0 means the first expiry.' });
  const probF = selectField({ label: 'Probability model', value: g.prob_model, options: [{ value: 'lognormal', label: 'Lognormal' }, { value: 'student_t', label: 'Fat-tailed (Student t)' }], onChange: () => { dofF.el.hidden = probF.value() !== 'student_t'; schedule(); } });
  const dofF = numberField({ label: 'Tail heaviness (dof)', value: g.dof, min: 2.1, max: 100, onInput: onChange });
  dofF.el.hidden = g.prob_model !== 'student_t';

  const legsHost = h('div');
  let legFields = [];
  function renderLegs() {
    legFields = [];
    const rows = legs.map((L, i) => {
      const isStock = L.instrument === 'stock';
      const instF = selectField({ label: `Leg ${i + 1} instrument`, value: L.instrument, options: [{ value: 'call', label: 'Call' }, { value: 'put', label: 'Put' }, { value: 'stock', label: 'Stock' }], onChange: (v) => { L.instrument = v; if (v === 'stock') { L.strike = null; L.days = null; } else { L.strike = L.strike ?? rnd(spotF.value() || 100); L.days = L.days ?? 30; } renderLegs(); schedule(); } });
      const sideF = selectField({ label: `Leg ${i + 1} side`, value: L.side, options: [{ value: 'long', label: 'Buy' }, { value: 'short', label: 'Sell' }], onChange: (v) => { L.side = v; schedule(); } });
      const qtyF = numberField({ label: `Leg ${i + 1} quantity`, value: L.quantity, min: 0.01, max: 10000, onInput: (f) => { L.quantity = f.value(); schedule(); } });
      const kF = numberField({ label: `Leg ${i + 1} strike`, value: L.strike, min: 0.0001, onInput: (f) => { L.strike = f.value(); schedule(); }, optional: isStock });
      const dF = numberField({ label: `Leg ${i + 1} days`, value: L.days, min: 1, max: 3650, integer: true, onInput: (f) => { L.days = f.value(); schedule(); }, optional: isStock });
      const pF = numberField({ label: `Leg ${i + 1} premium`, value: L.premium, min: 0, optional: true, placeholder: 'Model', onInput: (f) => { L.premium = f.value(); schedule(); } });
      const vF = numberField({ label: `Leg ${i + 1} volatility`, value: L.vol, percent: true, min: 0.001, max: 5, optional: true, placeholder: 'Global', onInput: (f) => { L.vol = f.value(); schedule(); } });
      if (isStock) { kF.input.disabled = true; dF.input.disabled = true; pF.input.disabled = true; vF.input.disabled = true; kF.input.placeholder = '—'; dF.input.placeholder = '—'; }
      for (const f of [instF, sideF, qtyF, kF, dF, pF, vF]) f.el.querySelector('.field-label').classList.add('visually-hidden', 'leg-label');
      legFields.push(qtyF, ...(isStock ? [] : [kF, dF, pF, vF]));
      const rm = h('button', { class: 'icon-btn', type: 'button', 'aria-label': `Remove leg ${i + 1}`, disabled: legs.length === 1 }, icon('trash'));
      rm.addEventListener('click', () => { legs.splice(i, 1); renderLegs(); schedule(); });
      return h('tr', null, [instF, sideF, qtyF, kF, dF, pF, vF].map((f) => h('td', null, f.el)), h('td', null, rm));
    });
    replace(legsHost, h('div', { class: 'table-wrap' }, h('table', { class: 'table table-compact leg-table' },
      h('thead', null, h('tr', null, ['Instrument', 'Side', 'Quantity', 'Strike', 'Days', 'Premium', 'Vol', ''].map((t) => h('th', { scope: 'col', text: t })))),
      h('tbody', null, rows))));
  }
  renderLegs();

  const presetBtns = h('div', { class: 'presets' }, Object.entries(PRESETS).map(([k, pr]) => {
    const b = button(pr.label, { cls: 'btn-compact', attrs: { 'aria-pressed': String(g.preset === k) } });
    b.addEventListener('click', () => {
      g.preset = k;
      presetBtns.querySelectorAll('button').forEach((x) => x.setAttribute('aria-pressed', 'false'));
      b.setAttribute('aria-pressed', 'true');
      legs = pr.legs(spotF.value() || 100);
      renderLegs();
      run();
    });
    return b;
  }));
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const out = h('div', { class: 'async-panel' });
  const req = () => {
    const S = spotF.value();
    const strikes = legs.filter((L) => L.instrument !== 'stock' && L.strike).map((L) => L.strike);
    const lo = Math.min(S, ...strikes), hi = Math.max(S, ...strikes);
    const ev = evalF.value() || 0;
    return {
      spot: S, rate: rateF.value(), dividend: divF.value(), vol: volF.value(), multiplier: multF.value(),
      legs: legs.map((L) => ({ instrument: L.instrument, side: L.side, quantity: L.quantity, strike: L.instrument === 'stock' ? null : L.strike, days: L.instrument === 'stock' ? null : L.days, premium: L.premium ?? null, vol: L.vol ?? null })),
      eval_days: ev, prob_model: probF.value(), dof: dofF.value() || 4,
      price_range: [Math.max(0.01, rnd(lo * 0.7)), rnd(hi * 1.3)],
    };
  };
  const run = liveRunner(out, statusEl, (signal) => {
    const b = req();
    prefs.set('qmd.strategy', { spot: b.spot, vol: b.vol, rate: b.rate, dividend: b.dividend, multiplier: b.multiplier, eval_days: b.eval_days, prob_model: b.prob_model, dof: b.dof, preset: g.preset, legs });
    return post('/api/options/strategy', b, { signal });
  }, (r, host) => renderStrategy(r, host, req()));
  const schedule = debounce(() => {
    if (allValid([spotF, volF, rateF, divF, multF, evalF, ...(probF.value() === 'student_t' ? [dofF] : []), ...legFields])) run();
  }, 400);

  root.appendChild(card({
    title: 'Position', sub: 'Start from a preset, then edit any leg. Premium and volatility are optional: blank legs are priced with Black–Scholes at the global volatility.',
    body: [presetBtns, h('div', { class: 'mt-16' }, legsHost),
      h('div', { class: 'row mt-12' }, button('Add leg', { iconName: 'plus', onClick: () => { legs.push(leg('call', 'long', 1, rnd(spotF.value() || 100))); renderLegs(); schedule(); } })),
      h('details', { class: 'advanced', open: true }, h('summary', { text: 'Market and model' }),
        h('div', { class: 'form-grid' }, spotF.el, volF.el, rateF.el, divF.el, multF.el, evalF.el, probF.el, dofF.el))],
  }));
  root.appendChild(h('div', { class: 'mt-16' }, statusEl, out));
  run();
}

function renderStrategy(r, host, b) {
  const gr = r.grid || {};
  const H = r.horizon_days;
  const maxExpiry = Math.max(0, ...b.legs.filter((L) => L.instrument !== 'stock').map((L) => L.days || 0));
  const atExpiry = H >= maxExpiry;
  const mainName = atExpiry ? 'At expiry' : `At day ${F.int(H)}`;
  const differs = (a, c) => a && c && a.some((v, i) => Math.abs(v - c[i]) > 1e-6 * (1 + Math.abs(v)));
  const series = [{ name: mainName, x: gr.prices, y: gr.horizon_pnl || gr.expiry_pnl, cls: 'c-own', fmt: (v) => F.signedMoney(v) }];
  if (differs(gr.expiry_pnl, gr.horizon_pnl)) series.push({ name: 'Each leg at its own expiry', x: gr.prices, y: gr.expiry_pnl, cls: 'c-other', thin: true, dash: true, fmt: (v) => F.signedMoney(v) });
  series.push({ name: 'Today', x: gr.prices, y: gr.today_pnl, cls: 'c-s1', dash: true, fmt: (v) => F.signedMoney(v) });
  const chartHost = h('div');
  const net = r.net_premium;
  const debit = net < 0;
  host.appendChild(h('div', { class: 'grid cols-side' },
    h('div', { class: 'stack' },
      card({
        title: 'Summary', body: [h('div', { class: 'stack', style: { gap: '12px' } },
          h('div', null, h('div', { class: 'stat-label', text: debit ? 'You pay' : 'You receive' }), h('div', { class: 'stat-value', text: F.money(Math.abs(net)) }),
            h('div', { class: 'stat-means', text: debit ? 'Net premium paid to open the position.' : 'Net premium received to open the position.' })),
          kv([
            ['Maximum profit', r.profit_unbounded ? status('good', 'Unbounded') : F.signedMoney(r.max_profit)],
            ['Maximum loss', r.loss_unbounded ? status('bad', 'Unbounded') : F.signedMoney(r.max_loss)],
            ['Breakeven', (r.breakevens || []).length ? r.breakevens.map((x) => F.price(x)).join(', ') : 'None in range'],
            ['Chance of profit', F.pct(r.prob_profit, 1)],
            ['Expected profit or loss', F.signedMoney(r.expected_pnl)],
          ]),
          h('p', { class: 'fine', text: `${mainName}, from 200,000 simulated prices under a ${b.prob_model === 'student_t' ? 'fat-tailed' : 'lognormal'} model with risk-neutral drift. That is a pricing assumption, not a forecast.` }),
          r.loss_unbounded ? callout('warn', 'Losses are not capped', h('p', { text: 'A short option without an offsetting leg can lose more than any premium received.' })) : null)],
      }),
      card({
        title: 'Position Greeks', sub: 'For the whole position, including the contract size.',
        body: [kv([
          ['Delta', `${F.signedNum(r.greeks && r.greeks.delta, 1)}`],
          ['Gamma', F.num(r.greeks && r.greeks.gamma, 3)],
          ['Vega', F.signedNum(r.greeks && r.greeks.vega, 2)],
          ['Theta', F.signedNum(r.greeks && r.greeks.theta, 2)],
        ]), means(`Like holding ${F.num(r.greeks && r.greeks.delta, 0)} units of the underlying right now. Each day that passes changes the value by about ${F.signedMoney(r.greeks && r.greeks.theta)}.`)],
      })),
    card({ title: 'Profit and loss', sub: 'Across underlying prices. Green shading is profit, red is loss.', body: [chartHost] })));
  lineChart(chartHost, {
    xType: 'number', series, height: 360, shadeSign: true, zeroLine: true, includeZero: true, xFormat: (v) => F.numFlex(v, 2), tipX: (v) => `Underlying at ${F.price(v)}`,
    yFormat: (v) => F.compact(v), ariaLabel: 'Profit and loss of the position across underlying prices',
    vlines: [{ x: b.spot, label: `Spot ${F.price(b.spot)}`, solid: true }, ...(r.breakevens || []).map((x) => ({ x, label: `Breakeven ${F.price(x)}` }))],
    toggle: true,
  });
  host.appendChild(card({
    cls: 'mt-16', title: 'Legs', body: [table([
      { key: 'index', label: 'Leg', render: (x) => { const L = b.legs[x.index] || {}; return `${L.side === 'long' ? 'Buy' : 'Sell'} ${F.numFlex(L.quantity, 2)} ${L.instrument}${L.instrument !== 'stock' ? ` ${F.price(L.strike)}, ${F.int(L.days)} days` : ''}`; } },
      { key: 'price', label: 'Price per unit', num: true, format: (v) => F.price(v, 3) },
      // cost is what the leg costs to open (positive when bought); cash flow is its negative.
      { key: 'cost', label: 'Cash flow', num: true, render: (x) => h('span', { class: -x.cost < 0 ? 'neg' : 'pos', text: F.signedMoney(-x.cost) }) },
      { key: 'delta', label: 'Delta', num: true, render: (x) => F.signedNum(x.greeks && x.greeks.delta, 1) },
    ], r.legs || [], { compact: true })],
  }));
}

/* ================================================================== Smile */
const SAMPLE = `# Sample chain, not market data
# strike, implied vol
70, 0.382
75, 0.346
80, 0.313
85, 0.284
90, 0.259
95, 0.238
100, 0.222
105, 0.211
110, 0.205
115, 0.204
120, 0.208
125, 0.216
130, 0.226`;

function parseChain(text) {
  const quotes = [];
  const errors = [];
  text.split(/\r?\n/).forEach((line, i) => {
    const t = line.trim();
    if (!t || t.startsWith('#') || /^strike/i.test(t)) return;
    const parts = t.split(/[,;\t ]+/).filter(Boolean);
    const n = i + 1;
    const strike = Number(parts[0]);
    if (!Number.isFinite(strike) || strike <= 0) { errors.push(`Line ${n}: the strike "${parts[0]}" is not a positive number.`); return; }
    if (parts.length === 2) {
      let iv = Number(parts[1].replace('%', ''));
      if (!Number.isFinite(iv) || iv <= 0) { errors.push(`Line ${n}: the volatility "${parts[1]}" is not a positive number.`); return; }
      if (parts[1].includes('%') || iv > 3) iv /= 100;
      quotes.push({ strike, iv });
    } else if (parts.length >= 3) {
      const price = Number(parts[1]);
      const ty = parts[2].toLowerCase();
      const type = ty.startsWith('c') ? 'call' : ty.startsWith('p') ? 'put' : null;
      if (!Number.isFinite(price) || price <= 0) { errors.push(`Line ${n}: the price "${parts[1]}" is not a positive number.`); return; }
      if (!type) { errors.push(`Line ${n}: the type "${parts[2]}" should be call or put.`); return; }
      quotes.push({ strike, price, type });
    } else errors.push(`Line ${n}: expected "strike, vol" or "strike, price, type".`);
  });
  return { quotes, errors };
}

function smile(root) {
  const s = { spot: 100, days: 45, rate: 0.04, dividend: 0, text: SAMPLE, ...prefs.get('qmd.smile', {}) };
  const spotF = numberField({ label: 'Underlying price', value: s.spot, min: 0.0001 });
  const daysF = numberField({ label: 'Days to expiry', value: s.days, min: 1, max: 3650, unit: 'days' });
  const rateF = numberField({ label: 'Interest rate', value: s.rate, percent: true, unit: '%', min: -0.1, max: 0.5 });
  const divF = numberField({ label: 'Dividend yield', value: s.dividend, percent: true, unit: '%', min: 0, max: 0.5 });
  const ta = h('textarea', { class: 'textarea', id: 'smile-quotes', rows: 14, spellcheck: false, value: s.text, 'aria-describedby': 'smile-quotes-hint' });
  const isSample = () => ta.value.trim() === SAMPLE.trim();
  const sampleNote = h('div', { class: 'mt-8' }, badge('Sample quotes, not market data', 'badge-synth'));
  ta.addEventListener('input', () => { sampleNote.hidden = !isSample(); });
  sampleNote.hidden = !isSample();
  const parseErr = h('div', { 'aria-live': 'polite' });
  const fitBtn = button('Fit smile', { kind: 'primary', type: 'submit' });
  const statusEl = h('div', { class: 'panel-status', 'aria-live': 'polite' });
  const out = h('div', { class: 'async-panel' });
  const form = h('form', { class: 'card sticky-side', novalidate: true },
    h('h2', { class: 'card-title', text: 'Quotes' }),
    h('div', { class: 'form-grid two mt-12' }, spotF.el, daysF.el, rateF.el, divF.el),
    h('div', { class: 'field mt-16' }, h('label', { class: 'field-label', for: 'smile-quotes', text: 'One quote per line' }), ta,
      h('div', { class: 'field-hint', id: 'smile-quotes-hint', text: 'strike, implied vol (0.22 or 22%), or strike, price, call or put. Lines starting with # are ignored. At least 5 quotes.' })),
    sampleNote, parseErr,
    h('div', { class: 'form-actions' }, fitBtn, button('Restore sample', { kind: 'ghost', onClick: () => { ta.value = SAMPLE; sampleNote.hidden = false; } })));
  let lastReq = null;
  const run = liveRunner(out, statusEl, (signal) => post('/api/options/smile', lastReq, { signal }), (r, host) => renderSmile(r, host, lastReq));
  function submit() {
    clear(parseErr);
    if (!validateAll([spotF, daysF, rateF, divF])) return;
    const { quotes, errors } = parseChain(ta.value);
    if (errors.length || quotes.length < 5) {
      const msgs = errors.slice(0, 6).map((t) => h('p', { text: t }));
      if (errors.length > 6) msgs.push(h('p', { text: `and ${errors.length - 6} more.` }));
      if (quotes.length < 5) msgs.push(h('p', { text: `Found ${quotes.length} usable quotes; at least 5 are needed.` }));
      parseErr.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'Check the quotes', ...msgs)));
      if (quotes.length < 5) return;
    }
    lastReq = { spot: spotF.value(), days: daysF.value(), rate: rateF.value(), dividend: divF.value(), quotes };
    prefs.set('qmd.smile', { spot: lastReq.spot, days: lastReq.days, rate: lastReq.rate, dividend: lastReq.dividend, text: ta.value });
    busy(fitBtn, run);
  }
  form.addEventListener('submit', (e) => { e.preventDefault(); submit(); });
  root.appendChild(h('div', { class: 'grid cols-side' }, form, h('div', { class: 'stack' }, statusEl, out)));
  submit();
}

function renderSmile(r, host, req) {
  const curveHost = h('div'), densHost = h('div');
  const bf = r.butterfly || {};
  const pts = r.points || [];
  host.appendChild(h('div', { class: 'stats stats-wide' },
    stat({ label: 'At-the-money vol', value: F.pct(r.atm_vol, 1), means: 'Fitted implied volatility at the forward price.' }),
    stat({ label: '25-delta skew', value: F.signedPct(r.skew_25d, 1), means: r.skew_25d > 0 ? '25-delta puts trade at a higher volatility than 25-delta calls: the market pays for crash protection.' : r.skew_25d < 0 ? '25-delta calls trade at a higher volatility than 25-delta puts.' : 'Puts and calls at the same distance trade at the same volatility.' }),
    stat({ label: 'Fit error', value: `${F.num((r.rmse_vol || 0) * 100, 2)} pts`, means: 'Root-mean-square gap between quoted and fitted vols.' }),
    stat({ label: 'Forward', value: F.price(r.forward), means: 'Spot carried forward at the rate minus the dividend yield.' })));
  host.appendChild(card({
    title: 'Fitted smile', sub: 'Raw SVI fitted to the quotes, in implied volatility.',
    actions: [bf.arbitrage_free ? status('good', 'No butterfly arbitrage') : status('bad', 'Butterfly arbitrage found')],
    body: [curveHost, means(bf.arbitrage_free
      ? `Durrleman's condition holds across the strikes checked (smallest g is ${F.num(bf.min_g, 3)}), so the implied density is never negative.`
      : `Durrleman's condition fails near strike ${F.price(bf.at_strike)} (g = ${F.num(bf.min_g, 3)}): the fit implies a negative probability there, and a butterfly spread would cost less than nothing.`)],
  }));
  lineChart(curveHost, {
    xType: 'number', height: 300, xFormat: (v) => F.numFlex(v, 1), tipX: (v) => `Strike ${F.price(v)}`, yFormat: (v) => F.pct(v, 0),
    series: [{ name: 'SVI fit', x: (r.curve || []).map((c) => c.strike), y: (r.curve || []).map((c) => c.iv), cls: 'c-s1', fmt: (v) => F.pct(v, 2) }],
    points: [{ name: 'Quotes', cls: 'c-s2', data: pts.map((p) => ({ x: p.strike, y: p.iv, tip: [`Strike ${F.price(p.strike)}`, `Quoted ${F.pct(p.iv, 2)}`, `Fitted ${F.pct(p.fitted_iv, 2)}`] })) }],
    vlines: [{ x: r.forward, label: 'Forward' }], legend: true, ariaLabel: 'Implied volatility smile with fitted curve',
  });
  host.appendChild(card({ title: 'Implied probability density', sub: 'What the fitted prices say about where the underlying ends up at expiry (Breeden–Litzenberger).', body: [densHost] }));
  lineChart(densHost, {
    xType: 'number', height: 240, xFormat: (v) => F.numFlex(v, 1), tipX: (v) => `Price ${F.price(v)}`, yFormat: (v) => F.num(v, 3), includeZero: true,
    series: [{ name: 'Density', x: (r.density || []).map((d) => d.strike), y: (r.density || []).map((d) => d.pdf), cls: 'c-s1', area: true, fmt: (v) => F.num(v, 4) }],
    vlines: [{ x: req.spot, label: 'Spot', solid: true }], ariaLabel: 'Risk-neutral density',
  });
  const svi = r.svi || {};
  host.appendChild(h('div', { class: 'stack' },
    card({
      title: 'SVI parameters', body: [
        h('div', { class: 'method' }, h('div', { class: 'formula', text: 'w(k) = a + b (ρ (k − m) + √((k − m)² + σ²))' })),
        kv([['a (level)', F.num(svi.a, 4)], ['b (wings)', F.num(svi.b, 4)], ['ρ (tilt)', F.num(svi.rho, 3)], ['m (shift)', F.num(svi.m, 4)], ['σ (curvature)', F.num(svi.sigma, 4)]]),
        h('p', { class: 'fine mt-8', text: 'w is total implied variance (vol² × time) and k is log-moneyness, ln(strike / forward).' })],
    }),
    card({
      title: 'Quote by quote', body: [table([
        { key: 'strike', label: 'Strike', num: true, format: (v) => F.price(v) },
        { key: 'iv', label: 'Quoted', num: true, format: (v) => F.pct(v, 2) },
        { key: 'fitted_iv', label: 'Fitted', num: true, format: (v) => F.pct(v, 2) },
        { key: 'err', label: 'Gap', num: true, render: (p) => `${F.signedNum((p.fitted_iv - p.iv) * 100, 2)} pts` },
      ], pts, { compact: true })],
    })));
}
