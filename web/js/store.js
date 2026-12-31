// Shared workspace state: the dataset list, saved portfolios, the active portfolio
// (remembered in localStorage) and a cache of full datasets with prices.

import { get } from './api.js';
import { prefs } from './ui.js';

const ACTIVE_KEY = 'qmd.portfolio';
const DEMO_NAME = 'Demo balanced portfolio';

class Store extends EventTarget {
  constructor() {
    super();
    this.datasets = [];
    this.portfolios = [];
    this.activeId = prefs.get(ACTIVE_KEY, null);
    this.health = null;
    this._full = new Map();
    this._pending = new Map();
  }

  async init() {
    const [ds, pf] = await Promise.all([get('/api/datasets'), get('/api/portfolios')]);
    this.datasets = (ds && ds.datasets) || [];
    this.portfolios = (pf && pf.portfolios) || [];
    this._fixActive(false);
  }

  async refreshDatasets() {
    const ds = await get('/api/datasets');
    this.datasets = (ds && ds.datasets) || [];
    for (const id of [...this._full.keys()]) if (!this.datasets.some((d) => d.id === id)) this._full.delete(id);
    this.dispatchEvent(new Event('datasets'));
  }

  async refreshPortfolios() {
    const pf = await get('/api/portfolios');
    this.portfolios = (pf && pf.portfolios) || [];
    this._fixActive(true);
    this.dispatchEvent(new Event('portfolios'));
  }

  _fixActive(notify) {
    const prev = this.activeId;
    if (!this.portfolios.some((p) => p.id === this.activeId)) {
      const demo = this.portfolios.find((p) => p.name === DEMO_NAME) || this.portfolios[0];
      this.activeId = demo ? demo.id : null;
      prefs.set(ACTIVE_KEY, this.activeId);
    }
    if (notify && prev !== this.activeId) this.dispatchEvent(new Event('active'));
  }

  setActive(id) {
    if (id === this.activeId) return;
    this.activeId = id;
    prefs.set(ACTIVE_KEY, id);
    this.dispatchEvent(new Event('active'));
  }

  active() { return this.portfolios.find((p) => p.id === this.activeId) || null; }
  portfolio(id) { return this.portfolios.find((p) => p.id === id) || null; }
  dataset(id) { return this.datasets.find((d) => d.id === id) || null; }
  /** Dataset the active portfolio is priced from, or the first dataset. */
  activeDatasetId() {
    const p = this.active();
    if (p && this.dataset(p.dataset)) return p.dataset;
    const demo = this.datasets.find((d) => d.id === 'demo');
    return demo ? demo.id : (this.datasets[0] ? this.datasets[0].id : null);
  }
  isSynthetic(datasetId) {
    const d = this.dataset(datasetId);
    return !!(d && d.synthetic);
  }

  /** Full dataset (assets, dates, prices), cached. */
  async loadDataset(id, signal) {
    if (this._full.has(id)) return this._full.get(id);
    if (this._pending.has(id)) return this._pending.get(id);
    const p = get('/api/datasets/' + encodeURIComponent(id), { signal })
      .then((d) => { this._full.set(id, d); return d; })
      .finally(() => this._pending.delete(id));
    this._pending.set(id, p);
    return p;
  }
  forgetDataset(id) { this._full.delete(id); }
  cachedDataset(id) { return this._full.get(id) || null; }
}

export const store = new Store();

/** Last price per symbol of a full dataset. */
export function lastPrices(ds) {
  const out = {};
  if (!ds || !ds.prices) return out;
  for (const [sym, arr] of Object.entries(ds.prices)) {
    for (let i = arr.length - 1; i >= 0; i--) {
      if (typeof arr[i] === 'number' && Number.isFinite(arr[i])) { out[sym] = arr[i]; break; }
    }
  }
  return out;
}

export const ASSET_CLASS_LABELS = {
  equity: 'Equity', bond: 'Bond', commodity: 'Commodity', real_estate: 'Real estate', cash: 'Cash', other: 'Other',
};
