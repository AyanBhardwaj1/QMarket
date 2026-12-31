// Overview: the active portfolio at a glance, and a door to every tool.

import { post } from '../api.js';
import { h, svg, stat, pageHead, asyncPanel, status } from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';
import { metaFor, noPortfolio, sectionHead } from './common.js';

export const portfolioAware = true;

const TOOLS = [
  { href: '#/risk', title: 'Portfolio risk', pitch: 'How much you could lose on a bad day, which holdings drive it, and how the estimate has held up.', icon: 'M12 3l7.5 3v5.5c0 4.6-3.2 8.3-7.5 9.5-4.3-1.2-7.5-4.9-7.5-9.5V6L12 3z' },
  { href: '#/optimize', title: 'Optimiser', pitch: 'Seven ways to weight a portfolio, each tested walk-forward with costs, and the trades to get there.', icon: 'M4 7h10M18 7h2M4 17h4M12 17h8M16 5v4M10 15v4' },
  { href: '#/plan', title: 'Goal planner', pitch: 'Your chances of reaching a savings target, what fees cost you, and a withdrawal you can sustain.', icon: 'M12 20.5a8.5 8.5 0 100-17 8.5 8.5 0 000 17zM12 16.5a4.5 4.5 0 100-9 4.5 4.5 0 000 9z' },
  { href: '#/options', title: 'Options lab', pitch: 'Price an option, see its Greeks, build a spread and read its payoff, or fit a volatility smile.', icon: 'M3.5 18.5h17M5 16c4-.3 6-2.3 8-6s3.5-5 6-5.5' },
  { href: '#/pairs', title: 'Pairs scanner', pitch: 'Find assets that move together, with a correction for how many pairs were tried.', icon: 'M3.5 15l4-4 3.5 2.5 4.5-6 5 4M3.5 19l4-3 3.5 1.5 4.5-4 5 2' },
  { href: '#/execution', title: 'Execution planner', pitch: 'Spread a large order over time to balance market impact against price risk.', icon: 'M4 5h3v14H4zM10.5 9h3v10h-3zM17 13h3v6h-3z' },
  { href: '#/arena', title: 'Arena', pitch: 'Trade live in a simulated order book against informed traders and a market-making bot.', icon: 'M7 4v3M7 15v5M17 4v6M17 17v3M5 7h4v8H5zM15 10h4v7h-4z' },
  { href: '#/data', title: 'Data and portfolios', pitch: 'Import price history from a CSV file and set up the portfolios you want to study.', icon: 'M4.5 5.5c0 1.4 3.4 2.5 7.5 2.5s7.5-1.1 7.5-2.5S16.1 3 12 3 4.5 4.1 4.5 5.5v13c0 1.4 3.4 2.5 7.5 2.5s7.5-1.1 7.5-2.5v-13' },
  { href: '#/methods', title: 'Methods', pitch: 'What each number is, how it is computed, and the paper it comes from.', icon: 'M4.5 5.5c2.5-1 5-1 7.5.5 2.5-1.5 5-1.5 7.5-.5v13c-2.5-1-5-1-7.5.5-2.5-1.5-5-1.5-7.5-.5v-13zM12 6v13' },
];

function toolCard(t) {
  const ic = svg('svg', { viewBox: '0 0 24 24', 'aria-hidden': 'true' }, svg('path', { d: t.icon }));
  return h('a', { class: 'card card-link tool-card', href: t.href },
    h('span', { class: 'tool-icon' }, ic),
    h('h3', { text: t.title }),
    h('p', { text: t.pitch }),
    h('span', { class: 'tool-go', text: 'Open' }));
}

export async function mount(page, ctx) {
  const p = ctx.store.active();
  const ds = p ? p.dataset : ctx.store.activeDatasetId();
  const head = pageHead({
    title: 'Overview',
    sub: p ? `Where the ${p.name} stands today, and the tools to look deeper.` : 'Set up a portfolio to see its risk at a glance.',
    meta: metaFor(ctx, { datasetId: ds, portfolio: p }),
  });
  page.appendChild(head);

  if (!p) {
    page.appendChild(h('section', { class: 'card' }, noPortfolio()));
  } else {
    const panel = asyncPanel({
      loadingText: 'Measuring portfolio risk',
      errorTitle: 'Risk figures could not be computed',
      load: (signal) => post('/api/risk', { portfolio: p.id, lookback_days: 756, confidence: 0.99, horizon_days: 1, cov_method: 'ledoit_wolf' }, { signal }),
      render: (r, el) => renderSummary(r, el, p, ctx, head),
    });
    page.appendChild(panel.el);
    panel.reload();
  }

  page.appendChild(h('div', { class: 'section' }, sectionHead('Tools', 'Each tool opens with sensible defaults on the active portfolio, so you can start reading results straight away.'),
    h('div', { class: 'grid cols-auto' }, TOOLS.map(toolCard))));
}

function renderSummary(r, el, p, ctx, head) {
  const meta = head.querySelector('.page-meta');
  if (meta && r.as_of && !meta.querySelector('[data-asof]')) {
    meta.appendChild(h('span', { class: 'badge', 'data-asof': '1', text: `Simulated date ${F.date(r.as_of)}` }));
  }
  const s = r.stats || {};
  const rec = (r.var || []).find((v) => v.model === r.recommended_model) || (r.var || [])[0] || null;
  const value = typeof r.value === 'number' ? r.value : p.value;
  const anyPass = (r.var || []).some((v) => v.backtest && v.backtest.pass);

  const hero = h('section', { class: 'card' },
    h('div', { class: 'grid cols-side', style: { alignItems: 'center' } },
      h('div', { class: 'stack', style: { gap: '6px' } },
        h('div', { class: 'stat-label', text: 'Portfolio value' }),
        h('div', { class: 'hero-value', text: F.money(value) }),
        h('p', { class: 'means' }, r.as_of ? `Priced at the close on ${F.date(r.as_of)}, the latest date in the dataset.` : 'Priced at the latest close in the dataset.'),
        typeof s.cagr === 'number' ? h('p', { class: 'means' }, `Over the last ${F.int((s.n_days || 0) / 252)} years it grew `,
          h('strong', { text: `${F.pct(s.cagr)} a year` }), ' on average.') : null,
        h('div', { class: 'row mt-8' }, h('a', { class: 'btn', href: '#/risk', text: 'Full risk report' }), h('a', { class: 'btn btn-ghost', href: '#/data', text: 'Edit holdings' }))),
      h('div', { 'aria-label': 'Growth of the portfolio' }, h('div', { class: 'stat-label', text: 'Value over the lookback period', style: { marginBottom: '6px' } }))));
  el.appendChild(hero);
  const chartHost = hero.querySelector('[aria-label="Growth of the portfolio"]');
  if (r.equity && r.equity.dates && r.equity.dates.length) {
    lineChart(chartHost, {
      xType: 'date', x: r.equity.dates, height: 200, table: false,
      series: [{ name: 'Value', y: r.equity.values, cls: 'c-own', area: true }],
      yFormat: (v) => F.compact(v), tipX: F.date, ariaLabel: 'Portfolio value over time',
    });
  }

  const tiles = h('div', { class: 'stats mt-16' },
    stat({
      label: 'Annual volatility', value: F.pct(s.ann_vol),
      means: typeof s.ann_vol === 'number' ? `In a typical year, returns land within about ±${F.pct(s.ann_vol, 0)} of the average.` : null,
    }),
    stat({
      label: '1-day loss limit (99% VaR)',
      value: rec ? (rec.var_value !== null && rec.var_value !== undefined ? F.money(rec.var_value, Math.abs(value) >= 10000 ? 0 : 2) : F.pct(rec.var)) : F.NA,
      sub: rec ? `${F.pct(rec.var, 2)} of value, ${rec.label}` : null,
      means: rec ? `On 99 trading days out of 100, the loss should be smaller than this.${anyPass ? '' : ' No model passed its backtest, so treat it with caution.'}` : null,
    }),
    stat({
      label: 'Max drawdown', value: F.pct(s.max_drawdown), tone: 'bad',
      means: 'The largest fall from a peak to a later low over the lookback.',
    }),
    stat({
      label: 'Sharpe ratio', value: F.num(s.sharpe),
      means: 'Return per unit of volatility. Over long periods, 0.5 is decent and above 1 is rare.',
    }));
  el.appendChild(tiles);
  if (rec && rec.backtest) {
    el.appendChild(h('div', { class: 'row mt-12' }, rec.backtest.pass
      ? status('good', 'VaR model passes its backtest')
      : status('warn', 'VaR model fails its backtest'),
    h('span', { class: 'fine', text: `${F.int(rec.backtest.exceptions)} losses beyond VaR in ${F.int(rec.backtest.days)} days, against ${F.num(rec.backtest.expected, 1)} expected.` })));
  }
}
