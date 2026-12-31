// Number, currency, percent and date formatting. Money is shown without a currency
// symbol because values are in the dataset's own currency, which the API leaves unlabelled.

const cache = new Map();
function nf(min, max, extra = {}) {
  const key = `${min}|${max}|${JSON.stringify(extra)}`;
  let f = cache.get(key);
  if (!f) {
    f = new Intl.NumberFormat(undefined, { minimumFractionDigits: min, maximumFractionDigits: max, ...extra });
    cache.set(key, f);
  }
  return f;
}
const MINUS = '\u2212';
const DASH = '\u2014';
const fix = (s) => (/[1-9]/.test(s) ? s.replace(/^-/, MINUS).replace(/(\s)-/, `$1${MINUS}`) : s.replace(/^-/, ''));
const bad = (v) => v === null || v === undefined || typeof v !== 'number' || !Number.isFinite(v);

/** Missing-value placeholder. */
export const NA = DASH;

/** Plain number with a fixed number of decimals. */
export function num(v, digits = 2) {
  if (bad(v)) return NA;
  return fix(nf(digits, digits).format(v));
}
/** Number with up to `digits` decimals, trailing zeros dropped. */
export function numFlex(v, digits = 4) {
  if (bad(v)) return NA;
  return fix(nf(0, digits).format(v));
}
export function int(v) {
  if (bad(v)) return NA;
  return fix(nf(0, 0).format(Math.round(v)));
}
/** Sign for a formatted magnitude; none when it rounds to zero. */
function signOf(v, s) { return /[1-9]/.test(s) ? (v > 0 ? '+' : v < 0 ? MINUS : '') : ''; }

export function signedNum(v, digits = 2) {
  if (bad(v)) return NA;
  const s = nf(digits, digits).format(Math.abs(v));
  return signOf(v, s) + s;
}

/** Money in the dataset currency. Values of 10,000 or more drop the decimals. */
export function money(v, digits) {
  if (bad(v)) return NA;
  const d = digits ?? (Math.abs(v) >= 10000 ? 0 : 2);
  return fix(nf(d, d).format(v));
}
export function signedMoney(v, digits) {
  if (bad(v)) return NA;
  const d = digits ?? (Math.abs(v) >= 10000 ? 0 : 2);
  const s = nf(d, d).format(Math.abs(v));
  return signOf(v, s) + s;
}
/** Compact money for axes and tight spaces: 1.2M, 350K. */
export function compact(v, digits = 1) {
  if (bad(v)) return NA;
  const a = Math.abs(v);
  if (a < 1000) return fix(nf(0, a < 10 ? 2 : a < 100 ? 1 : 0).format(v));
  return fix(nf(0, digits, { notation: 'compact', compactDisplay: 'short' }).format(v));
}

/** Fraction as percent: 0.0512 -> "5.1%". */
export function pct(v, digits = 1) {
  if (bad(v)) return NA;
  return fix(nf(digits, digits).format(v * 100)) + '%';
}
export function signedPct(v, digits = 1) {
  if (bad(v)) return NA;
  const s = nf(digits, digits).format(Math.abs(v * 100));
  return signOf(v, s) + s + '%';
}
/** Fraction as basis points. */
export function bps(v, digits = 1) {
  if (bad(v)) return NA;
  return fix(nf(digits, digits).format(v)) + ' bps';
}
/** p-values: small ones in scientific notation. */
export function pval(v) {
  if (bad(v)) return NA;
  if (v < 0.0001) return '<0.0001';
  if (v < 0.01) return nf(2, 5, { maximumSignificantDigits: 2 }).format(v);
  return nf(3, 3).format(v);
}

const dateFmt = new Intl.DateTimeFormat(undefined, { year: 'numeric', month: 'short', day: 'numeric', timeZone: 'UTC' });
const monthFmt = new Intl.DateTimeFormat(undefined, { year: 'numeric', month: 'short', timeZone: 'UTC' });
const dtFmt = new Intl.DateTimeFormat(undefined, { year: 'numeric', month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' });

/** "2025-12-31" -> UTC milliseconds. */
export function parseDate(s) {
  if (typeof s !== 'string') return NaN;
  const m = /^(\d{4})-(\d{2})-(\d{2})/.exec(s);
  return m ? Date.UTC(+m[1], +m[2] - 1, +m[3]) : NaN;
}
export function date(s) {
  const t = typeof s === 'number' ? s : parseDate(s);
  return Number.isFinite(t) ? dateFmt.format(t) : (s ? String(s) : NA);
}
export function month(s) {
  const t = typeof s === 'number' ? s : parseDate(s);
  return Number.isFinite(t) ? monthFmt.format(t) : NA;
}
/** Timestamps from the server (ISO strings or epoch seconds). */
export function dateTime(v) {
  if (v === null || v === undefined || v === '') return NA;
  let t = typeof v === 'number' ? (v < 1e12 ? v * 1000 : v) : Date.parse(v);
  return Number.isFinite(t) ? dtFmt.format(t) : String(v);
}
/** Seconds -> "m:ss". */
export function clock(sec) {
  if (bad(sec)) return NA;
  const s = Math.max(0, Math.round(sec));
  const m = Math.floor(s / 60);
  return `${m}:${String(s % 60).padStart(2, '0')}`;
}
/** Years from months, for axes. */
export function years(v, digits = 0) {
  if (bad(v)) return NA;
  return nf(0, digits).format(v);
}
/** Price with decimals matching the tick size. */
export function tickDecimals(tick) {
  if (!tick || tick >= 1) return 0;
  return Math.min(6, Math.max(0, Math.ceil(-Math.log10(tick) - 1e-9)));
}
export function price(v, decimals = 2) {
  if (bad(v)) return NA;
  return fix(nf(decimals, decimals).format(v));
}
/** "1 of 3" style plural helper. */
export function plural(n, one, many) {
  return `${int(n)} ${n === 1 ? one : (many || one + 's')}`;
}
