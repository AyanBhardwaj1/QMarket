// A small SVG chart library: line and multi-line charts with bands, markers, reference
// lines, a hover crosshair and tooltip; histograms; column charts; square and grid heatmaps. Charts
// redraw on resize with ResizeObserver and colour themselves through CSS classes
// (c-s1, c-s2, c-own, c-other, c-text), so they follow the light and dark themes.

import { h, svg, clear, uid } from './ui.js';
import * as F from './fmt.js';

const DAY = 864e5;

/* ---------------- Scales and ticks ---------------- */
function niceStep(span, count) {
  const raw = span / Math.max(1, count);
  const mag = Math.pow(10, Math.floor(Math.log10(raw)));
  const r = raw / mag;
  return (r >= 7.5 ? 10 : r >= 3.5 ? 5 : r >= 1.5 ? 2 : 1) * mag;
}
const decimalsOf = (step) => Math.max(0, -Math.floor(Math.log10(step) + 1e-9));
/** Nice tick values covering [min, max]. Returns {ticks, min, max, step}. */
export function niceScale(min, max, count = 5, extend = true) {
  if (!Number.isFinite(min) || !Number.isFinite(max)) { min = 0; max = 1; }
  if (min === max) { const d = Math.abs(min) * 0.1 || 1; min -= d; max += d; }
  const step = niceStep(max - min, count);
  const lo = extend ? Math.floor(min / step + 1e-9) * step : min;
  const hi = extend ? Math.ceil(max / step - 1e-9) * step : max;
  const ticks = [];
  const dec = decimalsOf(step) + 2;
  for (let v = Math.ceil(lo / step - 1e-9) * step; v <= hi + step * 1e-6; v += step) ticks.push(Number(v.toFixed(dec)));
  return { ticks, min: lo, max: hi, step };
}

const MONTHS = [1, 2, 3, 6, 12, 24, 60, 120, 240];
const DAYS = [1, 2, 7, 14];
const mFmt = new Intl.DateTimeFormat(undefined, { month: 'short', timeZone: 'UTC' });
const dmFmt = new Intl.DateTimeFormat(undefined, { month: 'short', day: 'numeric', timeZone: 'UTC' });
/** Calendar-aligned date ticks between two UTC timestamps. */
export function dateTicks(t0, t1, maxTicks) {
  const spanDays = (t1 - t0) / DAY;
  if (spanDays <= 45) {
    const step = DAYS.find((d) => spanDays / d <= maxTicks) || 14;
    const out = [];
    let t = Math.ceil(t0 / DAY) * DAY;
    if (step === 7 || step === 14) { const dow = new Date(t).getUTCDay(); t += ((8 - dow) % 7) * DAY; }
    for (; t <= t1; t += step * DAY) out.push({ t, label: dmFmt.format(t) });
    return out;
  }
  const months = spanDays / 30.44;
  const step = MONTHS.find((m) => months / m <= maxTicks) || 240;
  const d0 = new Date(t0);
  let y = d0.getUTCFullYear(), m = d0.getUTCMonth();
  if (d0.getUTCDate() > 1 || d0.getUTCHours() > 0) m += 1;
  let idx = y * 12 + m;
  idx = Math.ceil(idx / step) * step;
  const out = [];
  for (;; idx += step) {
    const yy = Math.floor(idx / 12), mm = idx % 12;
    const t = Date.UTC(yy, mm, 1);
    if (t > t1) break;
    const label = step >= 12 || mm === 0 ? String(yy) : mFmt.format(t);
    out.push({ t, label });
  }
  return out;
}

/* ---------------- Text measurement ---------------- */
let mctx = null;
let fontFamily = null;
export function textWidth(s, size = 12, weight = 400) {
  if (!mctx) mctx = document.createElement('canvas').getContext('2d');
  if (!fontFamily) fontFamily = getComputedStyle(document.body).fontFamily || 'system-ui, sans-serif';
  mctx.font = `${weight} ${size}px ${fontFamily}`;
  return mctx.measureText(String(s)).width;
}

/** Resolve CSS colour tokens (which may use light-dark()) to concrete colours for canvas drawing. */
export function resolveColors(vars) {
  const probe = document.createElement('span');
  probe.style.position = 'absolute';
  probe.style.visibility = 'hidden';
  document.body.appendChild(probe);
  const out = {};
  for (const [k, v] of Object.entries(vars)) {
    probe.style.color = '';
    probe.style.color = v;
    out[k] = getComputedStyle(probe).color;
  }
  probe.remove();
  return out;
}

/* ---------------- Helpers ---------------- */
function bisect(xs, x) {
  let lo = 0, hi = xs.length - 1;
  if (hi < 0) return -1;
  while (hi - lo > 1) {
    const mid = (lo + hi) >> 1;
    if (xs[mid] < x) lo = mid; else hi = mid;
  }
  return Math.abs(xs[lo] - x) <= Math.abs(xs[hi] - x) ? lo : hi;
}
const finite = (v) => typeof v === 'number' && Number.isFinite(v);
function toX(v, mode) { return mode === 'date' ? (typeof v === 'number' ? v : F.parseDate(v)) : Number(v); }

function observe(root, draw) {
  let lastW = -1;
  let raf = 0;
  const ro = new ResizeObserver(() => {
    if (!root.isConnected) { ro.disconnect(); return; }
    const w = Math.round(root.clientWidth);
    if (w === lastW || w === 0) return;
    lastW = w;
    cancelAnimationFrame(raf);
    raf = requestAnimationFrame(() => draw(w));
  });
  ro.observe(root);
  return { force() { lastW = -1; const w = Math.round(root.clientWidth); if (w > 0) { lastW = w; draw(w); } }, ro };
}

function placeTip(tip, root, px, py, plotRight) {
  tip.style.display = 'block';
  const tw = tip.offsetWidth, th = tip.offsetHeight;
  const W = root.clientWidth;
  let left = px + 14;
  if (left + tw > Math.min(W, plotRight + 40)) left = px - tw - 14;
  if (left < 0) left = Math.max(0, Math.min(W - tw, px - tw / 2));
  let top = py - th / 2;
  top = Math.max(0, Math.min(top, root.clientHeight - th));
  tip.style.left = `${Math.round(left)}px`;
  tip.style.top = `${Math.round(top)}px`;
}

function keyFor(kind, cls, dashed) {
  if (kind === 'band') return h('span', { class: `key-band ${cls}`, 'aria-hidden': 'true' });
  if (kind === 'point') return h('span', { class: `key-dot ${cls}`, 'aria-hidden': 'true' });
  if (kind === 'block') return h('span', { class: `key-block ${cls}`, 'aria-hidden': 'true' });
  if (kind === 'tri-up' || kind === 'tri-down') return h('span', { class: `key-tri ${kind} ${cls}`, 'aria-hidden': 'true' });
  return h('span', { class: `key-line ${cls}${dashed ? ' dashed' : ''}`, 'aria-hidden': 'true' });
}

function decimate(xs, ys, px, x0, x1) {
  // Min/max per pixel column keeps spikes visible when there are many more points than pixels.
  const n = xs.length;
  if (n <= px * 3) return null;
  const outX = [], outY = [];
  const bw = (x1 - x0) / px;
  let i = 0;
  for (let b = 0; b < px && i < n; b++) {
    const end = x0 + (b + 1) * bw;
    let mn = Infinity, mx = -Infinity, imn = -1, imx = -1;
    const start = i;
    while (i < n && (xs[i] <= end || b === px - 1)) {
      const y = ys[i];
      if (finite(y)) { if (y < mn) { mn = y; imn = i; } if (y > mx) { mx = y; imx = i; } }
      i++;
    }
    if (imn < 0) { if (i > start) { outX.push(xs[start]); outY.push(null); } continue; }
    if (imn < imx) { outX.push(xs[imn], xs[imx]); outY.push(mn, mx); } else if (imn > imx) { outX.push(xs[imx], xs[imn]); outY.push(mx, mn); } else { outX.push(xs[imn]); outY.push(mn); }
  }
  return { xs: outX, ys: outY };
}

/* ---------------- Line chart ---------------- */
/**
 * lineChart(container, opts)
 * opts: {
 *   xType: 'date' | 'number', x: shared x array,
 *   series: [{ name, x, y, cls, dash, thin, area, step, hidden, fmt, noTip }],
 *   bands: [{ name, x, lo, hi, cls, opacity, fmt, values }],
 *     values: optional, what the band stands for at each x (a share in a stacked area, say); the tooltip
 *     and the data table then show it instead of "lo to hi".
 *   regions: [{ x0, x1, name, cls, opacity }]: shaded vertical spans behind the data (regimes, say), with
 *     regionLabel naming them in the tooltip and the data table, regionLegend: [{ name, cls }] to fix the
 *     order of their legend keys (default: each name once, in order of appearance) and regionOpacity (0.16).
 *   points: [{ name, cls, shape: 'circle'|'up'|'down', r, data: [{x, y, tip}] }],
 *   hlines: [{ y, label, solid }], vlines: [{ x, label, solid, cls }],
 *   yFormat, xFormat, tipX, height, yMin, yMax, includeZero, zeroLine, shadeSign,
 *   ariaLabel, legend (bool), table (bool), xTicks (count), yTicks, xLabel, xPad (fraction of x range),
 * }
 */
export function lineChart(container, opts) {
  const root = h('div', { class: 'chart' });
  const legendEl = h('div', { class: 'chart-legend' });
  const plotEl = h('div', { style: { position: 'relative' } });
  const tip = h('div', { class: 'chart-tip', role: 'presentation' });
  const tableEl = h('div');
  root.append(legendEl, plotEl, tableEl);
  plotEl.appendChild(tip);
  container.appendChild(root);
  const hidden = new Set();
  let O = opts;
  let geom = null;
  let hoverIdx = null;

  function norm() {
    const mode = O.xType || 'number';
    const series = (O.series || []).map((s, i) => {
      const xr = s.x || O.x || [];
      return { ...s, i, xs: xr.map((v) => toX(v, mode)), ys: s.y || [] };
    });
    const bands = (O.bands || []).map((b) => {
      const xr = b.x || O.x || [];
      return { ...b, xs: xr.map((v) => toX(v, mode)) };
    });
    const points = (O.points || []).map((p) => ({ ...p, data: (p.data || []).map((d) => ({ ...d, xv: toX(d.x, mode) })) }));
    const regions = (O.regions || []).map((r) => ({ ...r, a: toX(r.x0, mode), b: toX(r.x1, mode) })).filter((r) => finite(r.a) && finite(r.b) && r.b >= r.a);
    return { mode, series, bands, points, regions };
  }

  /** The region containing x; at a boundary shared by two regions, the later one. */
  function regionAt(N, x) {
    let found = null;
    for (const r of N.regions) if (r.a <= x && x <= r.b) found = r;
    return found;
  }

  function buildLegend(N) {
    clear(legendEl);
    const items = [];
    for (const s of N.series) if (s.name && !s.noLegend) items.push({ kind: 'line', s });
    for (const b of N.bands) if (b.name && !b.noLegend) items.push({ kind: 'band', b });
    for (const p of N.points) if (p.name && !p.noLegend) items.push({ kind: 'point', p });
    const regionKeys = O.regionLegend || N.regions.filter((r, i) => r.name && N.regions.findIndex((q) => q.name === r.name) === i);
    for (const r of regionKeys) if (r.name) items.push({ kind: 'region', r });
    const show = O.legend !== undefined ? O.legend : items.length >= 2;
    legendEl.hidden = !show;
    if (!show) return;
    for (const it of items) {
      if (it.kind === 'line') {
        const canToggle = N.series.length > 1 && O.toggle !== false;
        const b = h(canToggle ? 'button' : 'span', {
          class: ['legend-item', !canToggle && 'static'], type: canToggle ? 'button' : null,
          'aria-pressed': canToggle ? String(!hidden.has(it.s.i)) : null,
        }, keyFor('line', it.s.cls || 'c-s1', it.s.dash), it.s.name);
        if (canToggle) b.addEventListener('click', () => {
          if (hidden.has(it.s.i)) hidden.delete(it.s.i); else hidden.add(it.s.i);
          b.setAttribute('aria-pressed', String(!hidden.has(it.s.i)));
          obs.force();
        });
        legendEl.appendChild(b);
      } else if (it.kind === 'band') {
        legendEl.appendChild(h('span', { class: 'legend-item static' }, keyFor('band', it.b.cls || 'c-s1'), it.b.name));
      } else if (it.kind === 'region') {
        legendEl.appendChild(h('span', { class: 'legend-item static' }, keyFor('band', it.r.cls || 'c-s1'), it.r.name));
      } else {
        legendEl.appendChild(h('span', { class: 'legend-item static' }, keyFor(it.p.shape === 'up' || it.p.shape === 'down' ? `tri-${it.p.shape}` : 'point', it.p.cls || 'c-own'), it.p.name));
      }
    }
  }

  function buildTable(N) {
    clear(tableEl);
    if (O.table === false) return;
    const prim = N.series.find((s) => s.xs.length) || null;
    if (!prim && !N.bands.length) return;
    const base = prim || N.bands[0];
    const n = base.xs.length;
    if (!n) return;
    const maxRows = 60;
    const idxs = [];
    if (n <= maxRows) for (let i = 0; i < n; i++) idxs.push(i);
    else { for (let k = 0; k < maxRows; k++) idxs.push(Math.round((k * (n - 1)) / (maxRows - 1))); }
    const xf = O.tipX || O.xFormat || ((v) => (N.mode === 'date' ? F.date(v) : F.numFlex(v, 2)));
    const cols = [h('th', { scope: 'col', text: O.xLabel || (N.mode === 'date' ? 'Date' : 'x') })];
    for (const s of N.series) if (s.name) cols.push(h('th', { scope: 'col', class: 'num', text: s.name }));
    for (const b of N.bands) if (b.name) cols.push(h('th', { scope: 'col', class: 'num', text: b.name }));
    if (N.regions.length) cols.push(h('th', { scope: 'col', text: O.regionLabel || 'Region' }));
    const rows = idxs.map((i) => {
      const xv = base.xs[i];
      const tds = [h('td', { class: 'nowrap', text: xf(xv) })];
      for (const s of N.series) {
        if (!s.name) continue;
        const j = s.xs === base.xs ? i : bisect(s.xs, xv);
        const f = s.fmt || O.yFormat || ((v) => F.num(v));
        tds.push(h('td', { class: 'num', text: j >= 0 && finite(s.ys[j]) ? f(s.ys[j]) : F.NA }));
      }
      for (const b of N.bands) {
        if (!b.name) continue;
        const j = bisect(b.xs, xv);
        const f = b.fmt || O.yFormat || ((v) => F.num(v));
        tds.push(h('td', { class: 'num', text: j < 0 ? F.NA : b.values ? (finite(b.values[j]) ? f(b.values[j]) : F.NA) : `${f(b.lo[j])} to ${f(b.hi[j])}` }));
      }
      if (N.regions.length) { const rg = regionAt(N, xv); tds.push(h('td', { text: rg && rg.name ? rg.name : F.NA })); }
      return h('tr', null, tds);
    });
    tableEl.appendChild(h('details', { class: 'chart-table' },
      h('summary', { text: n > maxRows ? `Data table (${maxRows} of ${F.int(n)} points)` : 'Data table' }),
      h('div', { class: 'table-wrap' }, h('table', { class: 'table table-compact' }, h('thead', null, h('tr', null, cols)), h('tbody', null, rows)))));
  }

  function draw(W) {
    const N = norm();
    const H = O.height || 260;
    const yFmt = O.yFormat || ((v) => F.num(v));
    const vis = N.series.filter((s) => !hidden.has(s.i) && s.xs.length);
    // Domains
    let x0 = Infinity, x1 = -Infinity, y0 = Infinity, y1 = -Infinity;
    const scanX = (xs) => { for (const x of xs) if (finite(x)) { if (x < x0) x0 = x; if (x > x1) x1 = x; } };
    const scanY = (ys) => { for (const y of ys) if (finite(y)) { if (y < y0) y0 = y; if (y > y1) y1 = y; } };
    for (const s of vis) { scanX(s.xs); scanY(s.ys); }
    for (const b of N.bands) { scanX(b.xs); scanY(b.lo); scanY(b.hi); }
    for (const p of N.points) for (const d of p.data) { if (finite(d.xv)) { x0 = Math.min(x0, d.xv); x1 = Math.max(x1, d.xv); } if (finite(d.y)) { y0 = Math.min(y0, d.y); y1 = Math.max(y1, d.y); } }
    for (const l of O.hlines || []) if (finite(l.y) && l.inDomain !== false) { y0 = Math.min(y0, l.y); y1 = Math.max(y1, l.y); }
    for (const l of O.vlines || []) if (finite(l.x) && l.inDomain) { x0 = Math.min(x0, l.x); x1 = Math.max(x1, l.x); }
    if (O.xMin !== undefined) x0 = O.xMin;
    if (O.xMax !== undefined) x1 = O.xMax;
    if (!finite(x0) || !finite(x1)) { x0 = 0; x1 = 1; }
    if (x0 === x1) { x0 -= 1; x1 += 1; }
    if (O.xPad) { const pad = (x1 - x0) * O.xPad; if (O.xMin === undefined) x0 -= pad; if (O.xMax === undefined) x1 += pad; }
    if (O.includeZero) { y0 = Math.min(y0, 0); y1 = Math.max(y1, 0); }
    if (!finite(y0) || !finite(y1)) { y0 = 0; y1 = 1; }
    if (O.yMin !== undefined) y0 = O.yMin;
    if (O.yMax !== undefined) y1 = O.yMax;
    const pad = (y1 - y0) * (O.yPad ?? 0.04);
    let lo = O.yMin !== undefined ? y0 : y0 - pad;
    let hi = O.yMax !== undefined ? y1 : y1 + pad;
    if (y0 >= 0 && lo < 0) lo = 0;
    if (y1 <= 0 && hi > 0) hi = 0;
    // Fewer ticks when the formatter would print two of them the same (a
    // range of a few ticks formatted to whole ticks, say).
    let yCount = O.yTicks || (H < 200 ? 4 : 5);
    let ys = niceScale(lo, hi, yCount, O.niceY !== false);
    let yLabels = ys.ticks.map(yFmt);
    while (yCount > 2 && new Set(yLabels).size < yLabels.length) {
      ys = niceScale(lo, hi, --yCount, O.niceY !== false);
      yLabels = ys.ticks.map(yFmt);
    }
    const ml = Math.ceil(Math.max(24, ...yLabels.map((s) => textWidth(s))) + 10);
    const mr = O.marginRight ?? 14;
    const mt = 10, mb = O.xLabel ? 44 : 28;
    const pw = Math.max(40, W - ml - mr), ph = Math.max(40, H - mt - mb);
    const sx = (x) => ml + ((x - x0) / (x1 - x0)) * pw;
    const sy = (y) => mt + (1 - (y - ys.min) / (ys.max - ys.min)) * ph;
    const inv = (px) => x0 + ((px - ml) / pw) * (x1 - x0);

    const g = svg('svg', {
      width: W, height: H, viewBox: `0 0 ${W} ${H}`, role: 'img', 'aria-label': O.ariaLabel || 'Chart', tabindex: O.hover === false ? null : 0,
    });
    const clipId = uid('clip');
    const defs = svg('defs', null, svg('clipPath', { id: clipId }, svg('rect', { x: ml, y: mt - 2, width: pw, height: ph + 4 })));
    g.appendChild(defs);
    // Grid and y axis labels
    const grid = svg('g');
    ys.ticks.forEach((t, i) => {
      const y = Math.round(sy(t)) + 0.5;
      grid.appendChild(svg('line', { class: 'grid-line', x1: ml, x2: ml + pw, y1: y, y2: y }));
      grid.appendChild(svg('text', { class: 'tick-label', x: ml - 8, y: y + 4, 'text-anchor': 'end', text: yLabels[i] }));
    });
    // X ticks
    let xt;
    const maxXT = Math.max(2, Math.floor(pw / (N.mode === 'date' ? 80 : 70)));
    if (N.mode === 'date') xt = dateTicks(x0, x1, Math.min(maxXT, O.xTicks || 8));
    else {
      const sc = niceScale(x0, x1, Math.min(maxXT, O.xTicks || 6), false);
      const xf = O.xFormat || ((v) => F.numFlex(v, 2));
      xt = sc.ticks.filter((t) => t >= x0 - 1e-9 && t <= x1 + 1e-9).map((t) => ({ t, label: xf(t) }));
    }
    let lastRight = -Infinity;
    for (const tk of xt) {
      const x = Math.round(sx(tk.t)) + 0.5;
      const w = textWidth(tk.label);
      const left = x - w / 2;
      if (left < lastRight + 8 || left < 0 || x + w / 2 > W) continue;
      lastRight = x + w / 2;
      grid.appendChild(svg('line', { class: 'grid-line', x1: x, x2: x, y1: mt, y2: mt + ph, 'stroke-opacity': 0.6 }));
      grid.appendChild(svg('text', { class: 'tick-label', x, y: mt + ph + 18, 'text-anchor': 'middle', text: tk.label }));
    }
    grid.appendChild(svg('line', { class: 'axis-line', x1: ml, x2: ml + pw, y1: mt + ph + 0.5, y2: mt + ph + 0.5 }));
    if (O.xLabel) grid.appendChild(svg('text', { class: 'axis-title', x: ml + pw / 2, y: H - 6, 'text-anchor': 'middle', text: O.xLabel }));
    g.appendChild(grid);

    const plot = svg('g', { 'clip-path': `url(#${clipId})` });
    // Regions, behind everything else
    for (const r of N.regions) {
      const a = Math.max(r.a, x0), b = Math.min(r.b, x1);
      if (b < a) continue;
      plot.appendChild(svg('rect', {
        class: `band ${r.cls || 'c-s1'}`, x: sx(a).toFixed(1), y: mt, width: Math.max(1, sx(b) - sx(a)).toFixed(1), height: ph,
        'fill-opacity': r.opacity ?? O.regionOpacity ?? 0.16,
      }));
    }
    // Bands
    for (const b of N.bands) {
      let d = '';
      let started = false;
      for (let i = 0; i < b.xs.length; i++) { if (!finite(b.hi[i])) continue; d += `${started ? 'L' : 'M'}${sx(b.xs[i]).toFixed(1)},${sy(b.hi[i]).toFixed(1)}`; started = true; }
      for (let i = b.xs.length - 1; i >= 0; i--) { if (!finite(b.lo[i])) continue; d += `L${sx(b.xs[i]).toFixed(1)},${sy(b.lo[i]).toFixed(1)}`; }
      if (d) plot.appendChild(svg('path', { class: `band ${b.cls || 'c-s1'}`, d: d + 'Z', 'fill-opacity': b.opacity ?? 0.18 }));
    }
    // Zero line
    if ((O.zeroLine || O.shadeSign) && ys.min < 0 && ys.max > 0) {
      const yz = Math.round(sy(0)) + 0.5;
      plot.appendChild(svg('line', { class: 'zero-line', x1: ml, x2: ml + pw, y1: yz, y2: yz }));
    }
    // Series paths
    const paths = [];
    for (const s of vis) {
      let xs = s.xs, yv = s.ys;
      const dec = s.step ? null : decimate(xs, yv, pw, x0, x1);
      if (dec) { xs = dec.xs; yv = dec.ys; }
      let d = '';
      let pen = false;
      let prevY = null;
      for (let i = 0; i < xs.length; i++) {
        const y = yv[i];
        if (!finite(y) || !finite(xs[i])) { pen = false; continue; }
        const X = sx(xs[i]).toFixed(1), Y = sy(y).toFixed(1);
        if (!pen) { d += `M${X},${Y}`; pen = true; } else if (s.step) d += `H${X}V${Y}`; else d += `L${X},${Y}`;
        prevY = Y;
      }
      if (!d) continue;
      if (s.area || (O.shadeSign && s.i === 0)) {
        const base = ys.min <= 0 && ys.max >= 0 ? sy(0) : sy(ys.min);
        const firstX = sx(xs.find((x, i) => finite(yv[i])));
        let lastX = firstX;
        for (let i = xs.length - 1; i >= 0; i--) if (finite(yv[i])) { lastX = sx(xs[i]); break; }
        const ad = `${d}L${lastX.toFixed(1)},${base.toFixed(1)}L${firstX.toFixed(1)},${base.toFixed(1)}Z`;
        if (O.shadeSign && s.i === 0) {
          const up = uid('clip'), dn = uid('clip');
          defs.appendChild(svg('clipPath', { id: up }, svg('rect', { x: ml, y: mt, width: pw, height: Math.max(0, base - mt) })));
          defs.appendChild(svg('clipPath', { id: dn }, svg('rect', { x: ml, y: base, width: pw, height: Math.max(0, mt + ph - base) })));
          plot.appendChild(svg('path', { class: 'area c-good', d: ad, 'clip-path': `url(#${up})` }));
          plot.appendChild(svg('path', { class: 'area c-bad', d: ad, 'clip-path': `url(#${dn})` }));
        } else plot.appendChild(svg('path', { class: `area ${s.cls || 'c-s1'}`, d: ad }));
      }
      paths.push(svg('path', { class: ['series', s.cls || 'c-s1', s.dash && 'dashed', s.thin && 'thin'], d }));
      void prevY;
    }
    // Reference lines drawn under data lines, over bands; their labels go in a
    // layer above the data so a series never crosses the text.
    const refs = svg('g');
    const refLabels = svg('g');
    for (const l of O.hlines || []) {
      if (!finite(l.y) || l.y < ys.min || l.y > ys.max) continue;
      const y = Math.round(sy(l.y)) + 0.5;
      refs.appendChild(svg('line', { class: ['ref-line', l.solid && 'solid'], x1: ml, x2: ml + pw, y1: y, y2: y }));
      if (l.label) refLabels.appendChild(svg('text', { class: 'ref-label', x: ml + pw - 4, y: y - 6, 'text-anchor': 'end', text: l.label }));
    }
    const vlab = [];
    for (const l of O.vlines || []) {
      if (!finite(l.x) || l.x < x0 || l.x > x1) continue;
      const x = Math.round(sx(l.x)) + 0.5;
      refs.appendChild(svg('line', { class: ['ref-line', l.solid && 'solid'], x1: x, x2: x, y1: mt, y2: mt + ph }));
      if (l.label) {
        const w = textWidth(l.label, 12, 600);
        let lx = x + 5, anchor = 'start';
        if (lx + w > ml + pw) { lx = x - 5; anchor = 'end'; }
        let row = 0;
        const span = anchor === 'start' ? [lx, lx + w] : [lx - w, lx];
        while (vlab.some((v) => v.row === row && !(span[1] + 6 < v.a || span[0] - 6 > v.b))) row++;
        vlab.push({ row, a: span[0], b: span[1] });
        refLabels.appendChild(svg('text', { class: 'ref-label', x: lx, y: mt + 14 + row * 16, 'text-anchor': anchor, text: l.label }));
      }
    }
    plot.appendChild(refs);
    for (const p of paths) plot.appendChild(p);
    // Points
    const ptsG = svg('g');
    const ptIndex = [];
    for (const p of N.points) {
      const r = p.r || 4.5;
      for (const d of p.data) {
        if (!finite(d.xv) || !finite(d.y)) continue;
        const X = sx(d.xv), Y = sy(d.y);
        const rr = d.r || r;
        let el;
        if (p.shape === 'up' || p.shape === 'down') {
          const k = rr * 1.25;
          const dd = p.shape === 'up'
            ? `M${X},${Y - k}L${X + k},${Y + k * 0.8}L${X - k},${Y + k * 0.8}Z`
            : `M${X},${Y + k}L${X + k},${Y - k * 0.8}L${X - k},${Y - k * 0.8}Z`;
          el = svg('path', { class: `pt ${d.cls || p.cls || 'c-own'}`, d: dd });
        } else el = svg('circle', { class: `pt ${d.cls || p.cls || 'c-own'}`, cx: X, cy: Y, r: rr, 'fill-opacity': p.opacity ?? 1 });
        ptsG.appendChild(el);
        ptIndex.push({ X, Y, d, p });
      }
    }
    plot.appendChild(ptsG);
    plot.appendChild(refLabels);
    g.appendChild(plot);
    g.appendChild(svg('rect', { class: 'plot-frame', x: ml - 1, y: mt - 1, width: pw + 2, height: ph + 2, rx: 4 }));

    // Hover layer
    const hover = svg('g', { style: { display: 'none' } });
    const cross = svg('line', { class: 'crosshair', y1: mt, y2: mt + ph });
    hover.appendChild(cross);
    const dots = vis.map((s) => { const c = svg('circle', { class: `hover-dot ${s.cls || 'c-s1'}`, r: 4.5 }); hover.appendChild(c); return c; });
    g.appendChild(hover);
    const overlay = svg('rect', { class: 'overlay', x: ml, y: mt, width: pw, height: ph });
    g.appendChild(overlay);

    const prim = vis[0] || null;
    const xFmtTip = O.tipX || O.xFormat || ((v) => (N.mode === 'date' ? F.date(v) : F.numFlex(v, 2)));
    function showAt(xv, py) {
      if (!prim && !N.bands.length) return;
      const baseXs = prim ? prim.xs : N.bands[0].xs;
      const idx = bisect(baseXs, xv);
      if (idx < 0) return;
      hoverIdx = idx;
      const snapX = baseXs[idx];
      const X = sx(snapX);
      cross.setAttribute('x1', X); cross.setAttribute('x2', X);
      hover.style.display = '';
      clear(tip);
      tip.appendChild(h('div', { class: 'tip-head', text: xFmtTip(snapX) }));
      vis.forEach((s, k) => {
        const j = s === prim ? idx : bisect(s.xs, snapX);
        const v = j >= 0 ? s.ys[j] : null;
        const near = j >= 0 && Math.abs(s.xs[j] - snapX) <= (x1 - x0) / pw * 6;
        if (!finite(v) || !near) { dots[k].style.display = 'none'; return; }
        dots[k].style.display = '';
        dots[k].setAttribute('cx', X); dots[k].setAttribute('cy', sy(v));
        if (s.noTip) return;
        const f = s.fmt || yFmt;
        tip.appendChild(h('div', { class: 'tip-row' }, h('span', { class: 'tip-key' }, keyFor('line', s.cls || 'c-s1', s.dash), s.name || 'Value'), h('b', { text: f(v) })));
      });
      for (const b of N.bands) {
        if (!b.name || b.noTip) continue;
        const j = bisect(b.xs, snapX);
        if (j < 0) continue;
        const f = b.fmt || yFmt;
        const text = b.values ? (finite(b.values[j]) ? f(b.values[j]) : F.NA) : `${f(b.lo[j])} to ${f(b.hi[j])}`;
        tip.appendChild(h('div', { class: 'tip-row' }, h('span', { class: 'tip-key' }, keyFor('band', b.cls || 'c-s1'), b.name), h('b', { text })));
      }
      const rg = N.regions.length ? regionAt(N, snapX) : null;
      if (rg && rg.name) tip.appendChild(h('div', { class: 'tip-row' }, h('span', { class: 'tip-key' }, keyFor('band', rg.cls || 'c-s1'), O.regionLabel || 'Region'), h('b', { text: rg.name })));
      if (O.tipExtra) { const extra = O.tipExtra(snapX, idx); if (extra) tip.appendChild(extra); }
      placeTip(tip, plotEl, X, py ?? (mt + ph / 3), ml + pw);
    }
    function showPoint(pt) {
      hover.style.display = 'none';
      clear(tip);
      const lines = typeof pt.d.tip === 'function' ? pt.d.tip() : pt.d.tip;
      if (!lines) return false;
      tip.appendChild(h('div', { class: 'tip-head', text: Array.isArray(lines) ? lines[0] : lines }));
      if (Array.isArray(lines)) for (const l of lines.slice(1)) tip.appendChild(h('div', { class: 'tip-row', text: l }));
      placeTip(tip, plotEl, pt.X, pt.Y, ml + pw);
      return true;
    }
    function hide() { hover.style.display = 'none'; tip.style.display = 'none'; }
    if (O.hover !== false) {
      overlay.addEventListener('pointermove', (e) => {
        const r = g.getBoundingClientRect();
        const px = e.clientX - r.left, py = e.clientY - r.top;
        let best = null, bd = 14 * 14;
        for (const pt of ptIndex) {
          const dd = (pt.X - px) ** 2 + (pt.Y - py) ** 2;
          if (dd < bd && pt.d.tip) { bd = dd; best = pt; }
        }
        if (best && showPoint(best)) return;
        showAt(inv(px), py);
      });
      overlay.addEventListener('pointerleave', hide);
      g.addEventListener('blur', hide);
      g.addEventListener('focus', () => {
        const baseXs = prim ? prim.xs : (N.bands[0] ? N.bands[0].xs : []);
        if (!baseXs.length) return;
        if (hoverIdx === null || hoverIdx >= baseXs.length) hoverIdx = baseXs.length - 1;
        showAt(baseXs[hoverIdx]);
      });
      g.addEventListener('keydown', (e) => {
        const baseXs = prim ? prim.xs : (N.bands[0] ? N.bands[0].xs : []);
        if (!baseXs.length) return;
        const stepN = e.shiftKey ? Math.max(1, Math.round(baseXs.length / 20)) : Math.max(1, Math.round(baseXs.length / 200));
        if (e.key === 'ArrowRight' || e.key === 'ArrowLeft') {
          e.preventDefault();
          hoverIdx = Math.max(0, Math.min(baseXs.length - 1, (hoverIdx ?? baseXs.length - 1) + (e.key === 'ArrowRight' ? stepN : -stepN)));
          showAt(baseXs[hoverIdx]);
        } else if (e.key === 'Escape') hide();
      });
    }
    // Swap in the new SVG
    const old = plotEl.querySelector('svg');
    if (old) old.replaceWith(g); else plotEl.insertBefore(g, tip);
    tip.style.display = 'none';
    geom = { sx, sy, ml, mt, pw, ph };
  }

  const N0 = norm();
  buildLegend(N0);
  buildTable(N0);
  const obs = observe(root, draw);
  return {
    el: root,
    update(next) {
      O = { ...O, ...next };
      const N = norm();
      buildLegend(N);
      buildTable(N);
      obs.force();
    },
    geometry: () => geom,
  };
}

/* ---------------- Histogram ---------------- */
/** histogram(container, { edges, counts, xFormat, cls, height, markers: [{x, label}], barCls(lo, hi), ariaLabel, unit }) */
export function histogram(container, opts) {
  const root = h('div', { class: 'chart' });
  const plotEl = h('div', { style: { position: 'relative' } });
  const tip = h('div', { class: 'chart-tip' });
  plotEl.appendChild(tip);
  root.appendChild(plotEl);
  container.appendChild(root);
  const O = opts;
  function draw(W) {
    const H = O.height || 220;
    const { edges, counts } = O;
    const total = counts.reduce((a, b) => a + b, 0) || 1;
    const shares = counts.map((c) => c / total);
    const maxS = Math.max(...shares, 0.0001);
    const ysc = niceScale(0, maxS, 4);
    const yl = ysc.ticks.map((v) => F.pct(v, ysc.step < 0.01 ? 1 : 0));
    const ml = Math.ceil(Math.max(...yl.map((s) => textWidth(s))) + 10), mr = 12, mt = 10, mb = 28;
    const pw = W - ml - mr, ph = H - mt - mb;
    const x0 = edges[0], x1 = edges[edges.length - 1];
    const sx = (x) => ml + ((x - x0) / (x1 - x0 || 1)) * pw;
    const sy = (v) => mt + (1 - v / ysc.max) * ph;
    const g = svg('svg', { width: W, height: H, viewBox: `0 0 ${W} ${H}`, role: 'img', 'aria-label': O.ariaLabel || 'Histogram' });
    ysc.ticks.forEach((t, i) => {
      const y = Math.round(sy(t)) + 0.5;
      g.appendChild(svg('line', { class: 'grid-line', x1: ml, x2: ml + pw, y1: y, y2: y }));
      g.appendChild(svg('text', { class: 'tick-label', x: ml - 8, y: y + 4, 'text-anchor': 'end', text: yl[i] }));
    });
    const xf = O.xFormat || ((v) => F.compact(v));
    const xs = niceScale(x0, x1, Math.max(3, Math.floor(pw / 70)), false);
    let lastR = -Infinity;
    for (const t of xs.ticks) {
      if (t < x0 || t > x1) continue;
      const x = sx(t), lab = xf(t), w = textWidth(lab);
      if (x - w / 2 < lastR + 8 || x - w / 2 < 0 || x + w / 2 > W) continue;
      lastR = x + w / 2;
      g.appendChild(svg('text', { class: 'tick-label', x, y: mt + ph + 18, 'text-anchor': 'middle', text: lab }));
    }
    g.appendChild(svg('line', { class: 'axis-line', x1: ml, x2: ml + pw, y1: mt + ph + 0.5, y2: mt + ph + 0.5 }));
    const bars = svg('g');
    counts.forEach((c, i) => {
      const a = sx(edges[i]), b = sx(edges[i + 1]);
      const gap = b - a > 5 ? 2 : b - a > 2.5 ? 1 : 0;
      const w = Math.max(0.5, b - a - gap);
      const y = sy(shares[i]);
      const hgt = mt + ph - y;
      const cls = (O.barCls && O.barCls(edges[i], edges[i + 1])) || O.cls || 'c-s1';
      if (hgt > 0.2) {
        const r = Math.min(4, w / 2, hgt);
        const x = a + gap / 2;
        const d = `M${x},${mt + ph}V${y + r}Q${x},${y} ${x + r},${y}H${x + w - r}Q${x + w},${y} ${x + w},${y + r}V${mt + ph}Z`;
        bars.appendChild(svg('path', { class: `bar ${cls}`, d }));
      }
      const hit = svg('rect', { x: a, y: mt, width: Math.max(1, b - a), height: ph, fill: 'transparent' });
      hit.addEventListener('pointerenter', () => {
        clear(tip);
        tip.appendChild(h('div', { class: 'tip-head', text: `${xf(edges[i])} to ${xf(edges[i + 1])}` }));
        tip.appendChild(h('div', { class: 'tip-row' }, h('span', { text: O.unit || 'Share of paths' }), h('b', { text: F.pct(shares[i], 1) })));
        tip.appendChild(h('div', { class: 'tip-row' }, h('span', { text: 'Count' }), h('b', { text: F.int(c) })));
        placeTip(tip, plotEl, (a + b) / 2, Math.max(mt + 30, y), ml + pw);
      });
      hit.addEventListener('pointerleave', () => { tip.style.display = 'none'; });
      bars.appendChild(hit);
    });
    g.appendChild(bars);
    const vlab = [];
    for (const m of O.markers || []) {
      if (!finite(m.x) || m.x < x0 || m.x > x1) continue;
      const x = Math.round(sx(m.x)) + 0.5;
      g.appendChild(svg('line', { class: ['ref-line', m.solid && 'solid'], x1: x, x2: x, y1: mt, y2: mt + ph, 'pointer-events': 'none' }));
      if (m.label) {
        const w = textWidth(m.label, 12, 600);
        let lx = x + 5, anchor = 'start';
        if (lx + w > ml + pw) { lx = x - 5; anchor = 'end'; }
        const span = anchor === 'start' ? [lx, lx + w] : [lx - w, lx];
        let row = 0;
        while (vlab.some((v) => v.row === row && !(span[1] + 6 < v.a || span[0] - 6 > v.b))) row++;
        vlab.push({ row, a: span[0], b: span[1] });
        g.appendChild(svg('text', { class: 'ref-label', x: lx, y: mt + 14 + row * 16, 'text-anchor': anchor, text: m.label, 'pointer-events': 'none' }));
      }
    }
    const old = plotEl.querySelector('svg');
    if (old) old.replaceWith(g); else plotEl.insertBefore(g, tip);
  }
  const obs = observe(root, draw);
  return { el: root, update(n) { Object.assign(O, n); obs.force(); } };
}

/* ---------------- Column chart ---------------- */
/** columnChart(container, { categories, series: [{ name, values, cls }], yFormat, height, ariaLabel, valueLabels }) */
export function columnChart(container, opts) {
  const root = h('div', { class: 'chart' });
  const legendEl = h('div', { class: 'chart-legend' });
  const plotEl = h('div', { style: { position: 'relative' } });
  const tip = h('div', { class: 'chart-tip' });
  plotEl.appendChild(tip);
  root.append(legendEl, plotEl);
  container.appendChild(root);
  const O = opts;
  if (O.series.length >= 2) for (const s of O.series) legendEl.appendChild(h('span', { class: 'legend-item static' }, keyFor('block', s.cls || 'c-s1'), s.name));
  else legendEl.hidden = true;
  function draw(W) {
    const H = O.height || 220;
    const yf = O.yFormat || ((v) => F.num(v));
    let lo = 0, hi = 0;
    for (const s of O.series) for (const v of s.values) if (finite(v)) { lo = Math.min(lo, v); hi = Math.max(hi, v); }
    if (lo === hi) hi = 1;
    const span = hi - lo;
    if (lo < 0) lo -= span * 0.14; // room for value labels under negative bars
    if (hi > 0) hi += span * 0.08;
    const ysc = niceScale(lo, hi, 4);
    const yl = ysc.ticks.map(yf);
    const ml = Math.ceil(Math.max(...yl.map((s) => textWidth(s))) + 10), mr = 12, mt = 16, mb = 28;
    const pw = W - ml - mr, ph = H - mt - mb;
    const sy = (v) => mt + (1 - (v - ysc.min) / (ysc.max - ysc.min)) * ph;
    const g = svg('svg', { width: W, height: H, viewBox: `0 0 ${W} ${H}`, role: 'img', 'aria-label': O.ariaLabel || 'Column chart' });
    ysc.ticks.forEach((t, i) => {
      const y = Math.round(sy(t)) + 0.5;
      g.appendChild(svg('line', { class: t === 0 ? 'zero-line' : 'grid-line', x1: ml, x2: ml + pw, y1: y, y2: y }));
      g.appendChild(svg('text', { class: 'tick-label', x: ml - 8, y: y + 4, 'text-anchor': 'end', text: yl[i] }));
    });
    const nC = O.categories.length, nS = O.series.length;
    const band = pw / nC;
    const bw = Math.min(O.barWidth || 24, (band * 0.7) / nS);
    const y0 = sy(0);
    O.categories.forEach((cat, ci) => {
      const cx = ml + band * (ci + 0.5);
      g.appendChild(svg('text', { class: 'tick-label', x: cx, y: mt + ph + 18, 'text-anchor': 'middle', text: cat }));
      O.series.forEach((s, si) => {
        const v = s.values[ci];
        if (!finite(v)) return;
        const x = cx - (nS * bw + (nS - 1) * 2) / 2 + si * (bw + 2);
        const y = sy(v);
        const top = Math.min(y, y0), hgt = Math.abs(y - y0);
        const r = Math.min(4, bw / 2, hgt);
        const cls = (s.clsFor && s.clsFor(v)) || s.cls || 'c-s1';
        let d;
        if (v >= 0) d = `M${x},${y0}V${top + r}Q${x},${top} ${x + r},${top}H${x + bw - r}Q${x + bw},${top} ${x + bw},${top + r}V${y0}Z`;
        else d = `M${x},${y0}V${top + hgt - r}Q${x},${top + hgt} ${x + r},${top + hgt}H${x + bw - r}Q${x + bw},${top + hgt} ${x + bw},${top + hgt - r}V${y0}Z`;
        if (hgt > 0.3) g.appendChild(svg('path', { class: `bar ${cls}`, d }));
        if (O.valueLabels !== false) {
          const ly = v >= 0 ? top - 6 : top + hgt + 15;
          g.appendChild(svg('text', { class: 'ref-label', x: x + bw / 2, y: ly, 'text-anchor': 'middle', text: yf(v) }));
        }
        const hit = svg('rect', { x: x - 4, y: mt, width: bw + 8, height: ph, fill: 'transparent' });
        hit.addEventListener('pointerenter', () => {
          clear(tip);
          tip.appendChild(h('div', { class: 'tip-head', text: cat }));
          tip.appendChild(h('div', { class: 'tip-row' }, h('span', { class: 'tip-key' }, keyFor('block', cls), s.name), h('b', { text: yf(v) })));
          placeTip(tip, plotEl, x + bw / 2, top, ml + pw);
        });
        hit.addEventListener('pointerleave', () => { tip.style.display = 'none'; });
        g.appendChild(hit);
      });
    });
    const old = plotEl.querySelector('svg');
    if (old) old.replaceWith(g); else plotEl.insertBefore(g, tip);
  }
  const obs = observe(root, draw);
  return { el: root, update(n) { Object.assign(O, n); obs.force(); } };
}

/* ---------------- Heatmap ---------------- */
/** heatmap(container, { labels, matrix, format, min, max, ariaLabel, maxCell }) — diverging blue/neutral/orange. */
export function heatmap(container, opts) {
  const root = h('div', { class: 'chart' });
  const plotEl = h('div', { style: { position: 'relative' } });
  const tip = h('div', { class: 'chart-tip' });
  plotEl.appendChild(tip);
  const scale = h('div', { class: 'scale-legend' },
    h('span', { text: F.num(opts.min ?? -1, 1) }),
    h('span', { class: 'scale-bar', style: { background: 'linear-gradient(90deg, var(--s1), color-mix(in oklab, var(--s1) 8%, var(--card)), var(--card-3), color-mix(in oklab, var(--s2) 8%, var(--card)), var(--s2))' }, 'aria-hidden': 'true' }),
    h('span', { text: '+' + F.num(opts.max ?? 1, 1) }),
    h('span', { text: opts.scaleNote || 'Blue: move in opposite directions. Orange: move together.' }));
  root.append(plotEl, scale);
  container.appendChild(root);
  const O = opts;
  const fmtV = O.format || ((v) => F.num(v, 2));
  const mn = O.min ?? -1, mx = O.max ?? 1;
  function fill(v) {
    if (!finite(v)) return 'var(--card-2)';
    const t = v >= 0 ? Math.min(1, v / mx) : Math.min(1, v / mn);
    const p = Math.round(6 + t * 86);
    return `color-mix(in oklab, ${v >= 0 ? 'var(--s2)' : 'var(--s1)'} ${p}%, var(--card-3))`;
  }
  function textCol(v) {
    const t = v >= 0 ? v / mx : v / mn;
    if (t < 0.55) return 'var(--text)';
    return v >= 0 ? '#1a0a02' : '#ffffff';
  }
  function draw(W) {
    const L = O.labels, n = L.length;
    const lw = Math.ceil(Math.max(...L.map((s) => textWidth(s))) + 10);
    const topH = Math.ceil(Math.min(90, Math.max(...L.map((s) => textWidth(s))) * 0.75 + 14));
    const avail = Math.max(60, W - lw - 8);
    const cell = Math.max(18, Math.min(O.maxCell || 56, Math.floor(avail / n)));
    const Wt = lw + cell * n + 8, Ht = topH + cell * n + 4;
    const g = svg('svg', { width: Wt, height: Ht, viewBox: `0 0 ${Wt} ${Ht}`, role: 'img', 'aria-label': O.ariaLabel || 'Heatmap', style: { width: Wt + 'px', maxWidth: 'none' } });
    L.forEach((lab, i) => {
      g.appendChild(svg('text', { class: 'tick-label', x: lw - 8, y: topH + i * cell + cell / 2 + 4, 'text-anchor': 'end', text: lab }));
      const cx = lw + i * cell + cell / 2;
      g.appendChild(svg('text', { class: 'tick-label', x: cx, y: topH - 6, 'text-anchor': 'start', transform: `rotate(-45 ${cx} ${topH - 6})`, text: lab }));
    });
    const showText = cell >= 40;
    for (let i = 0; i < n; i++) {
      for (let j = 0; j < n; j++) {
        const v = O.matrix[i] && O.matrix[i][j];
        const x = lw + j * cell, y = topH + i * cell;
        const r = svg('rect', { class: 'cell', x, y, width: cell, height: cell, rx: 3, style: { fill: fill(v) } });
        r.addEventListener('pointerenter', () => {
          clear(tip);
          tip.appendChild(h('div', { class: 'tip-head', text: `${L[i]} and ${L[j]}` }));
          tip.appendChild(h('div', { class: 'tip-row' }, h('span', { text: O.valueName || 'Correlation' }), h('b', { text: fmtV(v) })));
          placeTip(tip, plotEl, x + cell / 2, y + cell / 2, Wt);
        });
        r.addEventListener('pointerleave', () => { tip.style.display = 'none'; });
        g.appendChild(r);
        if (showText && finite(v)) g.appendChild(svg('text', { class: 'cell-label', x: x + cell / 2, y: y + cell / 2 + 4, 'text-anchor': 'middle', style: { fill: textCol(v) }, text: F.num(v, 2).replace(/^0\./, '.').replace(/^−0\./, '−.') }));
      }
    }
    const old = plotEl.querySelector('svg');
    if (old) old.replaceWith(g); else plotEl.insertBefore(g, tip);
  }
  const obs = observe(root, draw);
  // Table view
  const rows = O.labels.map((lab, i) => h('tr', null, h('th', { scope: 'row', text: lab }), O.labels.map((_, j) => h('td', { class: 'num', text: fmtV(O.matrix[i][j]) }))));
  root.appendChild(h('details', { class: 'chart-table' }, h('summary', { text: 'Data table' }),
    h('div', { class: 'table-wrap' }, h('table', { class: 'table table-compact' },
      h('thead', null, h('tr', null, h('th', { scope: 'col', text: '' }), O.labels.map((l) => h('th', { scope: 'col', class: 'num', text: l })))),
      h('tbody', null, rows)))));
  return { el: root, update() { obs.force(); } };
}

/* ---------------- Grid heatmap ---------------- */
/**
 * gridHeatmap(container, { xLabels, yLabels, matrix, counts, xTitle, yTitle, format, valueName, bound, highlight,
 *   scaleNote, ariaLabel })
 * A rectangular grid of values over two parameters (rows = y, columns = x), coloured on the same diverging
 * blue/neutral/orange scale as heatmap(), symmetric around zero with |v| <= bound. Missing cells (null) are
 * left blank. highlight: {row, col} outlines one cell. With one row, yLabels is [''] and yTitle empty.
 */
export function gridHeatmap(container, opts) {
  const O = opts;
  const fmtV = O.format || ((v) => F.num(v, 2));
  const vals = O.matrix.flat().filter(finite);
  const bound = O.bound || Math.max(0.01, ...vals.map((v) => Math.abs(v)));
  const root = h('div', { class: 'chart' });
  const plotEl = h('div', { style: { position: 'relative', overflowX: 'auto', maxWidth: '100%' } });
  const tip = h('div', { class: 'chart-tip' });
  plotEl.appendChild(tip);
  const scale = h('div', { class: 'scale-legend' },
    h('span', { text: fmtV(-bound) }),
    h('span', { class: 'scale-bar', style: { background: 'linear-gradient(90deg, var(--s1), color-mix(in oklab, var(--s1) 8%, var(--card)), var(--card-3), color-mix(in oklab, var(--s2) 8%, var(--card)), var(--s2))' }, 'aria-hidden': 'true' }),
    h('span', { text: fmtV(bound) }),
    O.scaleNote ? h('span', { text: O.scaleNote }) : null);
  root.append(plotEl, scale);
  container.appendChild(root);
  const fill = (v) => {
    if (!finite(v)) return 'var(--card-2)';
    const t = Math.min(1, Math.abs(v) / bound);
    return `color-mix(in oklab, ${v >= 0 ? 'var(--s2)' : 'var(--s1)'} ${Math.round(6 + t * 86)}%, var(--card-3))`;
  };
  const textCol = (v) => (Math.abs(v) / bound < 0.55 ? 'var(--text)' : v >= 0 ? '#1a0a02' : '#ffffff');
  const nx = O.xLabels.length, ny = O.yLabels.length;
  function draw(W) {
    const yt = O.yTitle ? 20 : 0;
    const lw = Math.ceil(Math.max(0, ...O.yLabels.map((s) => textWidth(s))) + 10) + yt;
    const avail = Math.max(60, W - lw - 8);
    const cw = Math.max(30, Math.min(84, Math.floor(avail / nx)));
    const ch = Math.max(28, Math.min(44, Math.round(cw * 0.62)));
    const mt = 4, mb = 22 + (O.xTitle ? 20 : 0);
    const Wt = lw + cw * nx + 8, Ht = mt + ch * ny + mb;
    const g = svg('svg', { width: Wt, height: Ht, viewBox: `0 0 ${Wt} ${Ht}`, role: 'img', 'aria-label': O.ariaLabel || 'Heatmap', style: { width: Wt + 'px', maxWidth: 'none', display: 'block' } });
    O.yLabels.forEach((lab, i) => {
      g.appendChild(svg('text', { class: 'tick-label', x: lw - 8, y: mt + i * ch + ch / 2 + 4, 'text-anchor': 'end', text: lab }));
    });
    let lastR = -Infinity;
    O.xLabels.forEach((lab, j) => {
      const cx = lw + j * cw + cw / 2, w = textWidth(lab);
      if (cx - w / 2 < lastR + 4) return;
      lastR = cx + w / 2;
      g.appendChild(svg('text', { class: 'tick-label', x: cx, y: mt + ny * ch + 16, 'text-anchor': 'middle', text: lab }));
    });
    if (O.xTitle) g.appendChild(svg('text', { class: 'axis-title', x: lw + (cw * nx) / 2, y: Ht - 4, 'text-anchor': 'middle', text: O.xTitle }));
    if (O.yTitle) {
      const cy = mt + (ch * ny) / 2;
      g.appendChild(svg('text', { class: 'axis-title', x: 12, y: cy, 'text-anchor': 'middle', transform: `rotate(-90 12 ${cy})`, text: O.yTitle }));
    }
    const showText = cw >= 40;
    for (let i = 0; i < ny; i++) {
      for (let j = 0; j < nx; j++) {
        const v = O.matrix[i] ? O.matrix[i][j] : null;
        const x = lw + j * cw, y = mt + i * ch;
        const hl = O.highlight && O.highlight.row === i && O.highlight.col === j;
        const r = svg('rect', { class: 'cell', x, y, width: cw, height: ch, rx: 3, style: { fill: fill(v) } });
        r.addEventListener('pointerenter', () => {
          clear(tip);
          const head = [O.xTitle ? `${O.xTitle} ${O.xLabels[j]}` : O.xLabels[j], O.yTitle ? `${O.yTitle} ${O.yLabels[i]}` : null].filter(Boolean).join(', ');
          tip.appendChild(h('div', { class: 'tip-head', text: head }));
          tip.appendChild(h('div', { class: 'tip-row' }, h('span', { text: O.valueName || 'Value' }), h('b', { text: finite(v) ? fmtV(v) : 'Not run' })));
          const n = O.counts && O.counts[i] ? O.counts[i][j] : null;
          if (finite(n) && n > 1) tip.appendChild(h('div', { class: 'tip-row' }, h('span', { text: 'Average of' }), h('b', { text: F.plural(n, 'configuration') })));
          if (hl) tip.appendChild(h('div', { class: 'tip-row', text: O.highlightNote || 'Best' }));
          placeTip(tip, plotEl, x + cw / 2, y + ch / 2, Wt);
        });
        r.addEventListener('pointerleave', () => { tip.style.display = 'none'; });
        g.appendChild(r);
        if (showText && finite(v)) g.appendChild(svg('text', { class: 'cell-label', x: x + cw / 2, y: y + ch / 2 + 4, 'text-anchor': 'middle', style: { fill: textCol(v) }, text: fmtV(v) }));
        if (hl) g.appendChild(svg('rect', { x: x + 1.5, y: y + 1.5, width: cw - 3, height: ch - 3, rx: 3, fill: 'none', style: { stroke: 'var(--text)', strokeWidth: 2.5 }, 'pointer-events': 'none' }));
      }
    }
    const old = plotEl.querySelector('svg');
    if (old) old.replaceWith(g); else plotEl.insertBefore(g, tip);
  }
  const obs = observe(root, draw);
  const head = [h('th', { scope: 'col', text: O.yTitle ? `${O.yTitle} by ${O.xTitle || ''}`.trim() : (O.xTitle || '') })];
  O.xLabels.forEach((l) => head.push(h('th', { scope: 'col', class: 'num', text: l })));
  const rows = O.yLabels.map((lab, i) => h('tr', null, h('th', { scope: 'row', text: lab || O.valueName || 'Value' }),
    O.xLabels.map((_, j) => h('td', { class: 'num', text: finite(O.matrix[i] && O.matrix[i][j]) ? fmtV(O.matrix[i][j]) : F.NA }))));
  root.appendChild(h('details', { class: 'chart-table' }, h('summary', { text: 'Data table' }),
    h('div', { class: 'table-wrap' }, h('table', { class: 'table table-compact' }, h('thead', null, h('tr', null, head)), h('tbody', null, rows)))));
  return { el: root, update() { obs.force(); } };
}

/** Placeholder box with the chart's height, for empty charts. */
export function chartEmpty(container, text, height = 200) {
  const el = h('div', { class: 'chart-empty', style: { height: height + 'px' }, text });
  container.appendChild(el);
  return el;
}
