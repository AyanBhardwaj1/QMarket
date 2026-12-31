// Pieces shared by several views.

import { h, emptyState, syntheticBadge, badge } from '../ui.js';

export const LOOKBACKS = [
  { value: 252, label: '1 year' },
  { value: 504, label: '2 years' },
  { value: 756, label: '3 years' },
  { value: 1260, label: '5 years' },
  { value: 0, label: 'Full history' },
];

export const COV_METHODS = [
  { value: 'ledoit_wolf', label: 'Ledoit–Wolf shrinkage' },
  { value: 'ledoit_wolf_cc', label: 'Ledoit–Wolf, constant correlation' },
  { value: 'denoised', label: 'Marchenko–Pastur denoised' },
  { value: 'sample', label: 'Sample covariance' },
];

export const COV_EXPLAIN = {
  ledoit_wolf: 'Shrinks the noisy sample estimate toward a simple target, which makes it more stable out of sample.',
  ledoit_wolf_cc: 'Shrinks toward a matrix where every pair has the same correlation.',
  denoised: 'Removes eigenvalues that random-matrix theory says are indistinguishable from noise.',
  sample: 'The raw historical estimate. Noisy when there are many assets and few observations.',
};

/** Page meta badges: synthetic flag and the portfolio in use. */
export function metaFor(ctx, { datasetId, portfolio, asOf }) {
  const out = [];
  if (datasetId && ctx.store.isSynthetic(datasetId)) out.push(syntheticBadge());
  if (portfolio) out.push(badge(`Portfolio: ${portfolio.name}`));
  if (asOf) out.push(badge(`Data to ${asOf}`));
  return out;
}

/** Shown when a view needs a portfolio and none exists. */
export function noPortfolio() {
  return emptyState({
    title: 'No portfolio yet',
    message: 'Create a portfolio from the demo universe or your own data to use this tool.',
    action: h('a', { class: 'btn btn-primary', href: '#/data', text: 'Create a portfolio' }),
    iconName: 'file',
  });
}

/** Portfolio selector payload for analytics requests. */
export function selection(p) { return { portfolio: p.id }; }

export function sectionHead(title, sub, actions) {
  return h('div', { class: 'section-head' },
    h('div', null, h('h2', { class: 'section-title', text: title }), sub ? h('p', { class: 'section-sub' }, sub) : null),
    actions ? h('div', { class: 'row' }, actions) : null);
}

/** Stable colour class per asset class or index, used by small charts. */
export const SERIES_CLASSES = ['c-s1', 'c-s2', 'c-own', 'c-other'];
