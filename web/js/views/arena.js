// Arena: a live simulated limit order book streamed over WebSocket. Lobby, trading screen
// (canvas price chart, depth ladder, order ticket, open orders, activity, keyboard
// shortcuts), and the end-of-session report.

import { get, post, del, errorMessage, isAbort } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, icon, table, status, callout, stat, selectField, numberField,
  textField, toggleSwitch, segmented, validateAll, prefs, busy, badge, loadingState, errorState, emptyState,
  openModal, confirmDialog, toast,
} from '../ui.js';
import { lineChart, columnChart, resolveColors, niceScale } from '../charts.js';
import * as F from '../fmt.js';
import { historyCard, replayView } from './arena_replay.js';

const SCENARIOS = [
  { id: 'calm', name: 'Calm', desc: 'Small moves and steady two-sided flow. A good first session.', vol: 1, jumps: 0, informed: 1 },
  { id: 'normal', name: 'Normal', desc: 'Everyday conditions. Some traders know where the price is heading.', vol: 2, jumps: 0, informed: 2 },
  { id: 'volatile', name: 'Volatile', desc: 'Bigger moves and wider spreads. Inventory gets expensive quickly.', vol: 3, jumps: 0, informed: 2 },
  { id: 'news', name: 'News', desc: 'The hidden fair value jumps at random times. Watch for one-sided flow.', vol: 2, jumps: 3, informed: 3 },
];
const SCEN_NAME = Object.fromEntries(SCENARIOS.map((s) => [s.id, s.name]));
const REJECT_TEXT = {
  position_limit: (L) => `This order could take your position past the limit of ${F.int(L.max_position)} lots either way.`,
  order_size: (L) => `Orders must be between 1 and ${F.int(L.max_order_qty)} lots.`,
  open_orders: (L) => `You already have ${F.int(L.max_open_orders)} open orders. Cancel some first.`,
  bad_price: () => 'That price is not valid here: too far from the market or not a whole tick.',
  post_only_would_cross: () => 'A post-only order at that price would trade immediately. Move it away from the other side of the book.',
  unknown_order: () => 'That order was no longer open.',
  session_ended: () => 'The session has ended.',
};
const KIND_HINT = {
  limit: 'Rests in the book at your price until filled or cancelled.',
  market: 'Trades now against the best prices available.',
  ioc: 'Immediate or cancel: trades what it can at your price now, the rest is cancelled.',
  post_only: 'Rests in the book; rejected if it would trade immediately. Always earns the maker rebate.',
};
const SESS_KEY = 'qmd.arena.sessions';

function rememberSession(id, cfg) {
  const all = prefs.get(SESS_KEY, {});
  all[id] = { ...cfg, saved: Date.now() };
  const ids = Object.keys(all).sort((a, b) => all[b].saved - all[a].saved).slice(0, 20);
  prefs.set(SESS_KEY, Object.fromEntries(ids.map((k) => [k, all[k]])));
}
const sessionSettings = (id) => prefs.get(SESS_KEY, {})[id] || null;

let active = null;

export async function mount(page, ctx) {
  const [id, sub] = ctx.params;
  if (id === 'replay' && sub) active = replayView(page, ctx, sub);
  else if (id) active = trading(page, ctx, id);
  else lobby(page, ctx);
}
export function unmount() {
  if (active) { active.destroy(); active = null; }
}

/* ================================================================== Lobby */
function lobby(page, ctx) {
  const s = { scenario: 'normal', duration_s: 300, speed: 1, bot: true, ...prefs.get('qmd.arena', {}) };
  const pre = ctx.params && ctx.params.length ? null : prefs.get('qmd.arena.next', null);
  if (pre) { Object.assign(s, pre); prefs.set('qmd.arena.next', null); }
  page.appendChild(pageHead({
    title: 'Arena',
    sub: 'Trade in a live simulated market. Order flow arrives in bursts, and some traders know where the price is heading. Practise quoting, see when you get picked off, and compare yourself with a market-making bot.',
    meta: [badge('Simulated market, no real money', 'badge-synth')],
  }));
  const fs = h('fieldset', { class: 'fieldset' }, h('legend', { class: 'field-label', text: 'Market conditions' }));
  const grid = h('div', { class: 'scenario-grid' });
  fs.appendChild(grid);
  for (const sc of SCENARIOS) {
    const inp = h('input', { type: 'radio', name: 'scenario', value: sc.id, checked: s.scenario === sc.id, 'aria-describedby': `sc-${sc.id}-d` });
    const meter = (label, n) => h('div', { class: 'sc-meter-row' }, h('span', { class: 'sc-meter-label', text: label }),
      h('span', { class: 'sc-meter', role: 'img', 'aria-label': `${label}: ${n} of 3` }, [1, 2, 3].map((i) => h('i', { class: i <= n ? 'on' : '' }))));
    grid.appendChild(h('label', { class: 'scenario' }, inp,
      h('span', { class: 'sc-name' }, sc.name),
      h('span', { class: 'sc-desc', id: `sc-${sc.id}-d`, text: sc.desc }),
      h('span', { class: 'sc-meters' }, meter('Volatility', sc.vol), meter('Informed flow', sc.informed), meter('Jumps', sc.jumps))));
  }
  const durF = selectField({ label: 'Length', value: s.duration_s, options: [60, 120, 300, 600, 900].map((v) => ({ value: v, label: `${v / 60} min of market time` })) });
  const speedF = selectField({ label: 'Speed', value: s.speed, options: [0.5, 1, 2, 4, 8].map((v) => ({ value: v, label: v === 1 ? 'Real time' : `${v}× faster`.replace('0.5× faster', 'Half speed') })), hint: 'You can change it during the session.' });
  const botF = toggleSwitch({ label: 'Include the market-making bot', checked: s.bot !== false, hint: 'It quotes both sides of the book; compare your result with its.' });
  const nameF = textField({ label: 'Name on the leaderboard', value: prefs.get('qmd.player', ''), placeholder: 'anon', maxLength: 24, required: false });
  const seedF = numberField({ label: 'Seed', value: s.seed ?? null, min: 0, max: 2 ** 31 - 1, integer: true, optional: true, placeholder: 'Random', hint: 'Same seed, same market. Leave blank for a new one.' });
  const startBtn = button('Start session', { kind: 'primary', type: 'submit', iconName: 'play' });
  const err = h('div', { 'aria-live': 'polite' });
  const form = h('form', { class: 'card', novalidate: true, 'aria-label': 'New session' },
    h('h2', { class: 'card-title', text: 'New session' }), h('div', { class: 'mt-12' }, fs),
    h('div', { class: 'form-grid mt-16' }, durF.el, speedF.el, nameF.el, seedF.el), h('div', { class: 'mt-16' }, botF.el), err,
    h('div', { class: 'form-actions' }, startBtn));
  form.addEventListener('submit', async (e) => {
    e.preventDefault();
    clear(err);
    if (!validateAll([seedF, nameF])) return;
    const scenario = form.querySelector('input[name=scenario]:checked')?.value || 'normal';
    const name = (nameF.value() || '').trim();
    prefs.set('qmd.player', name);
    const body = { scenario, duration_s: Number(durF.value()), speed: Number(speedF.value()), bot: botF.value(), player: name || 'anon' };
    if (seedF.value() !== null) body.seed = seedF.value();
    prefs.set('qmd.arena', { scenario, duration_s: body.duration_s, speed: body.speed, bot: body.bot });
    await busy(startBtn, async () => {
      try {
        const r = await post('/api/arena/sessions', body);
        rememberSession(r.id, { ...body, seed: r.config ? r.config.seed : body.seed });
        ctx.navigate(`#/arena/${encodeURIComponent(r.id)}`);
      } catch (ex) {
        err.appendChild(h('div', { class: 'mt-12' }, callout('bad', 'The session could not start', h('p', { text: errorMessage(ex) }))));
      }
    });
  });

  const how = card({
    title: 'How it works', body: [h('ul', { class: 'plain-list' },
      h('li', { text: 'Prices move in ticks of 0.01. Quantities are lots of 100 shares.' }),
      h('li', { text: 'Resting orders that get filled earn a small rebate (maker). Orders that trade immediately pay a fee (taker).' }),
      h('li', { text: 'Your position, order size and number of open orders are capped, like a real risk desk would cap them.' }),
      h('li', { text: 'A hidden fair value drives the informed traders. It is revealed in the report, together with how prices moved after each of your fills.' })),
    h('h3', { class: 'field-label mt-16', text: 'Keyboard' }), shortcutList()],
  });

  const lbHost = h('div');
  const lb = card({ title: 'Leaderboard', sub: 'Best results on this computer, by profit.', body: [lbHost] });
  page.appendChild(h('div', { class: 'grid cols-lobby' }, form, how));
  page.appendChild(h('div', { class: 'section' }, lb));
  page.appendChild(h('div', { class: 'section' }, historyCard(ctx)));
  replace(lbHost, loadingState('Loading results'));
  get('/api/arena/leaderboard', { signal: ctx.signal }).then((r) => {
    const rows = (r.entries || []).map((e, i) => ({ ...e, rank: i + 1 }));
    if (!rows.length) { replace(lbHost, emptyState({ title: 'No finished sessions yet', message: 'Results appear here when a session ends.' })); return; }
    const me = prefs.get('qmd.player', '');
    replace(lbHost, table([
      { key: 'rank', label: '#', num: true },
      { key: 'player', label: 'Player' },
      { key: 'scenario', label: 'Market', format: (v) => SCEN_NAME[v] || v },
      { key: 'pnl', label: 'Profit', num: true, render: (x) => h('span', { class: x.pnl < 0 ? 'neg' : 'pos', text: F.signedMoney(x.pnl) }) },
      { key: 'fills', label: 'Fills', num: true, format: F.int },
      { key: 'markout_5s', label: '5 s markout', num: true, format: (v) => `${F.signedNum(v, 2)} ticks`, title: 'Average move in your favour 5 seconds after each fill' },
      { key: 'ended_at', label: 'Played', format: (v) => (v ? F.dateTime(v) : F.NA) },
      { key: 'seed', label: 'Seed', render: (x) => (x.seed === null || x.seed === undefined ? F.NA : button(`Play seed ${x.seed}`, { cls: 'btn-compact', attrs: { 'aria-label': `Play seed ${x.seed}, ${SCEN_NAME[x.scenario] || x.scenario} market` }, onClick: () => {
        const radio = form.querySelector(`input[name=scenario][value="${x.scenario}"]`);
        if (radio) radio.checked = true;
        seedF.set(x.seed);
        form.scrollIntoView({ behavior: 'smooth', block: 'start' });
        startBtn.focus({ preventScroll: true });
        toast(`Seed ${x.seed} set. Start the session when ready.`, 'info');
      } })) },
      { key: 'session', label: 'Replay', render: (x) => (x.session
        ? h('a', { class: 'btn btn-compact', href: `#/arena/replay/${encodeURIComponent(x.session)}`, 'aria-label': `Replay the session of ${x.player}, ${F.signedMoney(x.pnl)}`, text: 'Replay' })
        : h('span', { class: 'muted', text: F.NA })) },
    ], rows, { highlight: (x) => me && x.player === me, compact: true }));
  }).catch((e2) => { if (!isAbort(e2)) replace(lbHost, errorState(e2, null, 'The leaderboard could not be loaded')); });
}

function shortcutList() {
  const k = (...keys) => h('dt', null, keys.map((x, i) => [i ? ' ' : null, h('kbd', { text: x })]));
  return h('dl', { class: 'shortcut-list' },
    k('B'), h('dd', { text: 'Bid: buy limit at the best bid' }),
    k('S'), h('dd', { text: 'Offer: sell limit at the best ask' }),
    k('Shift', 'B'), h('dd', { text: 'Buy now at market' }),
    k('Shift', 'S'), h('dd', { text: 'Sell now at market' }),
    k('Esc'), h('dd', { text: 'Cancel all your orders' }),
    k('F'), h('dd', { text: 'Flatten: cancel all and close the position' }),
    k('Space'), h('dd', { text: 'Pause or resume' }),
    k('↑', '↓'), h('dd', { text: 'Ticket price up or down one tick' }),
    k('←', '→'), h('dd', { text: 'Ticket quantity down or up one lot' }),
    k('?'), h('dd', { text: 'Show or hide this list' }));
}

/* ================================================================== Trading */
function trading(page, ctx, id) {
  const S = {
    id, cfg: null, state: 'connecting', t: 0, remaining: null, speed: 1, book: { bids: [], asks: [] }, mid: null,
    you: { position: 0, cash: 0, pnl: 0, fees: 0, volume: 0, orders: [] }, bot: null,
    hist: [], trades: [], fills: [], pending: new Map(), seq: 0, cid: 0, ended: false, report: null, lastSeq: -1,
  };
  let ws = null, closing = false, raf = 0, dirty = true, destroyed = false;
  const cleanups = [];
  const settings = sessionSettings(id) || {};
  const wrap = h('div', { class: 'arena' });
  page.appendChild(wrap);
  replace(wrap, loadingState('Joining the session'));

  get(`/api/arena/sessions/${encodeURIComponent(id)}`, { signal: ctx.signal }).then((info) => {
    if (destroyed) return;
    if (info.state === 'ended') { showReport(info.report, info); return; }
    build();
    connect();
  }).catch((e) => {
    if (isAbort(e) || destroyed) return;
    replace(wrap, card({ body: [errorState(e, null, e.status === 404 ? 'This session no longer exists' : 'The session could not be opened'),
      h('div', { class: 'row', style: { justifyContent: 'center' } }, h('a', { class: 'btn btn-primary', href: '#/arena', text: 'Back to the lobby' }))] }));
  });

  // ---- DOM
  let el = {};
  function build() {
    clear(wrap);
    ctx.setTitle('Arena');
    const pauseBtn = button('Pause', { iconName: 'pause', attrs: { 'aria-keyshortcuts': 'Space' } });
    const speedSel = h('select', { class: 'select select-sm', id: 'arena-speed', title: 'Speed' }, [0.25, 0.5, 1, 2, 4, 8, 20].map((v) => h('option', { value: String(v), text: `${v}×` })));
    speedSel.value = String(settings.speed || 1);
    const helpBtn = button('Shortcuts', { iconName: 'keyboard', attrs: { 'aria-expanded': 'false', 'aria-controls': 'arena-help', 'aria-keyshortcuts': '?' } });
    const help = h('div', { class: 'popover', id: 'arena-help', role: 'dialog', 'aria-label': 'Keyboard shortcuts', hidden: true },
      h('div', { class: 'row-between' }, h('strong', { text: 'Keyboard shortcuts' }), h('button', { type: 'button', class: 'icon-btn', 'aria-label': 'Close shortcuts', on: { click: () => toggleHelp(false) } }, icon('x'))),
      h('p', { class: 'fine mt-8', text: 'Shortcuts use the quantity in the ticket. They are ignored while you type in a field.' }), h('div', { class: 'mt-12' }, shortcutList()));
    const endBtn = button('End session', { kind: 'ghost', cls: 'btn-danger-text', iconName: 'stop' });
    const stateEl = h('span', { class: 'ab-state' });
    const clockTime = h('span', { class: 'clock-time', text: '—:—' });
    const clockFill = h('div', { class: 'clock-fill' });
    const clockTrack = h('div', { class: 'clock-track', role: 'progressbar', 'aria-label': 'Session progress', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': '0' }, clockFill);
    const sc = settings.scenario;
    const title = h('span', { class: 'ab-title', text: sc ? `${SCEN_NAME[sc] || sc} market` : 'Live market' });
    const meta = h('span', { class: 'ab-meta', text: settings.seed !== undefined ? `Seed ${settings.seed}` : '' });
    const bar = h('div', { class: 'arena-bar' },
      h('div', { class: 'stack', style: { gap: '2px' } }, title, h('span', { class: 'row', style: { gap: '10px' } }, stateEl, meta)),
      h('div', { class: 'ab-spacer' }),
      h('div', { class: 'ab-controls' },
        h('div', { class: 'clock', title: 'Market time remaining' }, h('span', { class: 'visually-hidden', text: 'Time remaining' }), clockTime, clockTrack),
        pauseBtn, h('label', { class: 'visually-hidden', for: 'arena-speed', text: 'Speed' }), speedSel, h('div', { class: 'popover-anchor' }, helpBtn, help), endBtn));
    const banner = h('div', { 'aria-live': 'assertive' });
    const forkNote = h('div');

    // Readouts
    const ro = (label, sub) => {
      const v = h('div', { class: 'ro-value', text: F.NA });
      const s2 = h('div', { class: 'ro-sub', text: sub || '' });
      return { el: h('div', { class: 'readout' }, h('div', { class: 'ro-label', text: label }), v, s2), v, s: s2 };
    };
    const R = { pos: ro('Position', ''), pnl: ro('Profit and loss', 'Marked to the mid'), cash: ro('Cash', ''), fees: ro('Fees net of rebates', ''), vol: ro('Volume', 'Lots traded'), bot: ro('Bot profit', '') };
    const readouts = h('div', { class: 'readouts', 'aria-label': 'Your account' }, Object.values(R).map((x) => x.el));

    // Chart
    const canvas = h('canvas', { role: 'img', 'aria-label': 'Live price chart: mid price, best bid and ask, trades and your orders' });
    const tipEl = h('div', { class: 'chart-tip canvas-tip' });
    const winSeg = segmented({ label: 'Window', hideLabel: true, small: true, value: '60', options: [{ value: '30', label: '30 s' }, { value: '60', label: '1 min' }, { value: '180', label: '3 min' }, { value: 'all', label: 'All' }], onChange: () => { dirty = true; } });
    const legend = h('div', { class: 'chart-legend' },
      h('span', { class: 'legend-item static' }, h('span', { class: 'key-line c-text' }), 'Mid'),
      h('span', { class: 'legend-item static' }, h('span', { class: 'key-block c-other' }), 'Spread'),
      h('span', { class: 'legend-item static' }, h('span', { class: 'key-dot c-s2' }), 'Buyer-initiated trade'),
      h('span', { class: 'legend-item static' }, h('span', { class: 'key-dot c-s1' }), 'Seller-initiated trade'),
      h('span', { class: 'legend-item static' }, h('span', { class: 'key-line c-own dashed' }), 'Your orders and fills'));
    const chartCard = h('section', { class: 'card card-tight', 'aria-label': 'Price chart' },
      h('div', { class: 'row-between' }, h('h2', { class: 'card-title', text: 'Price' }), winSeg.el),
      legend, h('div', { class: 'price-canvas-wrap' }, canvas, tipEl));

    // Ladder
    const ladderBody = h('tbody');
    const ladderRows = { asks: [], bids: [] };
    const mkRow = (side, i) => {
      const qtyCell = h('div', { class: 'lv-cell' }, h('span', { class: 'depth' }), h('span', { class: 'qty' }));
      const pxBtn = h('button', { type: 'button', class: 'lv-px', tabIndex: -1 }, h('span', { class: 'px' }));
      const tagCell = h('div', { class: 'lv-cell left' });
      const tr = h('tr', { class: ['lv', side, i >= 5 && 'deep'] }, h('td', null, tagCell), h('td', null, h('div', { class: 'lv-cell' }, pxBtn)), h('td', null, qtyCell));
      tr.addEventListener('click', () => { const p = tr.dataset.price; if (p) { setTicketPrice(Number(p)); priceInput.focus({ preventScroll: true }); } });
      return { tr, qty: qtyCell.querySelector('.qty'), depth: qtyCell.querySelector('.depth'), px: pxBtn.querySelector('.px'), pxBtn, tag: tagCell, i };
    };
    for (let i = 9; i >= 0; i--) { const r = mkRow('ask', i); ladderRows.asks[i] = r; ladderBody.appendChild(r.tr); }
    const spreadCell = h('td', { colSpan: 3, text: 'Spread' });
    ladderBody.appendChild(h('tr', { class: 'spread-row' }, spreadCell));
    for (let i = 0; i < 10; i++) { const r = mkRow('bid', i); ladderRows.bids[i] = r; ladderBody.appendChild(r.tr); }
    const ladder = h('table', { class: 'ladder' },
      h('caption', { class: 'visually-hidden', text: 'Order book: asks above, bids below. Select a level to use its price in the ticket.' }),
      h('colgroup', null, h('col', { style: { width: '34%' } }), h('col', { style: { width: '33%' } }), h('col', { style: { width: '33%' } })),
      h('thead', null, h('tr', null, h('th', { scope: 'col', text: 'You / bot' }), h('th', { scope: 'col', text: 'Price' }), h('th', { scope: 'col', text: 'Lots' }))), ladderBody);
    const ladderCard = h('section', { class: 'card card-tight', 'aria-label': 'Order book' }, h('h2', { class: 'card-title', text: 'Order book' }), h('div', { class: 'mt-8' }, ladder));

    // Ticket
    const sideSeg = segmented({ label: 'Side', hideLabel: true, value: 'buy', cls: 'seg-buy-sell', full: true, options: [{ value: 'buy', label: 'Buy' }, { value: 'sell', label: 'Sell' }], onChange: () => updateTicket() });
    const kindF = selectField({ label: 'Order type', value: 'limit', options: [{ value: 'limit', label: 'Limit' }, { value: 'post_only', label: 'Post-only' }, { value: 'ioc', label: 'Immediate or cancel' }, { value: 'market', label: 'Market' }], onChange: () => updateTicket() });
    const kindHint = h('div', { class: 'field-hint' });
    kindF.el.appendChild(kindHint);
    const priceInput = h('input', { class: 'input', id: 'ticket-price', inputMode: 'decimal', autocomplete: 'off', 'aria-describedby': 'ticket-price-sub ticket-price-err' });
    const minus = h('button', { type: 'button', class: 'btn', 'aria-label': 'One tick lower' }, icon('minus'));
    const plus = h('button', { type: 'button', class: 'btn', 'aria-label': 'One tick higher' }, icon('plus'));
    minus.addEventListener('click', () => bumpPrice(-1));
    plus.addEventListener('click', () => bumpPrice(1));
    priceInput.addEventListener('input', () => { priceField.classList.remove('invalid'); updateTicket(); });
    const priceErr = h('div', { class: 'field-error', id: 'ticket-price-err' });
    const priceSub = h('div', { class: 'ticket-sub', id: 'ticket-price-sub' });
    const quick = h('div', { class: 'row', style: { gap: '6px' } },
      button('Best bid', { cls: 'btn-compact', onClick: () => quote('bid') }), button('Mid', { cls: 'btn-compact', onClick: () => quote('mid') }), button('Best ask', { cls: 'btn-compact', onClick: () => quote('ask') }));
    const priceField = h('div', { class: 'field' }, h('label', { class: 'field-label', for: 'ticket-price', text: 'Price' }),
      h('div', { class: 'ticket-price-row' }, minus, priceInput, plus), priceErr, priceSub, quick);
    const qtyF = numberField({ label: 'Lots', value: 5, min: 1, max: 50, integer: true, onInput: () => updateTicket() });
    const qtySub = h('div', { class: 'ticket-sub' });
    qtyF.el.appendChild(qtySub);
    const sendBtn = h('button', { type: 'submit', class: 'btn btn-buy btn-block' });
    const ticketErr = h('div', { 'aria-live': 'polite' });
    const ticket = h('form', { class: 'card card-tight ticket', novalidate: true, 'aria-label': 'Order ticket' },
      h('h2', { class: 'card-title', text: 'Ticket' }),
      h('div', { class: 'stack mt-8', style: { gap: '12px' } }, sideSeg.el, kindF.el, priceField, qtyF.el, ticketErr, sendBtn));
    ticket.addEventListener('submit', (e) => { e.preventDefault(); submitTicket(); });

    // Orders
    const ordersHost = h('div');
    const cancelAllBtn = button('Cancel all', { cls: 'btn-compact', attrs: { 'aria-keyshortcuts': 'Escape' }, onClick: () => send({ type: 'cancel_all' }) });
    const flattenBtn = button('Flatten', { cls: 'btn-compact', attrs: { 'aria-keyshortcuts': 'F' }, onClick: () => flatten() });
    const ordersCard = h('section', { class: 'card card-tight', 'aria-label': 'Your open orders' },
      h('div', { class: 'row-between' }, h('h2', { class: 'card-title', text: 'Open orders' }), h('div', { class: 'row', style: { gap: '6px' } }, cancelAllBtn, flattenBtn)),
      h('div', { class: 'mt-8' }, ordersHost));

    // Feed
    const feed = h('ul', { class: 'feed', 'aria-live': 'polite', 'aria-relevant': 'additions' });
    const feedCard = h('section', { class: 'card card-tight feed-card', 'aria-label': 'Activity' }, h('h2', { class: 'card-title', text: 'Activity' }), h('div', { class: 'mt-8' }, feed));

    wrap.append(bar, banner, forkNote, readouts, h('div', { class: 'arena-main' }, chartCard, ladderCard), h('div', { class: 'arena-lower' }, ticket, ordersCard, feedCard));
    el = { pauseBtn, speedSel, helpBtn, help, endBtn, stateEl, clockTime, clockFill, clockTrack, title, meta, banner, forkNote, R, canvas, tipEl, winSeg, ladderRows, spreadCell, sideSeg, kindF, kindHint, priceInput, priceErr, priceSub, priceField, qtyF, qtySub, sendBtn, ticketErr, ordersHost, feed };

    pauseBtn.addEventListener('click', () => togglePause());
    speedSel.addEventListener('change', () => send({ type: 'control', action: 'speed', value: Number(speedSel.value) }));
    helpBtn.addEventListener('click', () => toggleHelp());
    endBtn.addEventListener('click', async () => {
      const ok = await confirmEnd();
      if (ok) endSession();
    });
    const onDoc = (e) => { if (!el.help.hidden && !el.help.contains(e.target) && !el.helpBtn.contains(e.target)) toggleHelp(false); };
    document.addEventListener('pointerdown', onDoc);
    cleanups.push(() => document.removeEventListener('pointerdown', onDoc));
    document.addEventListener('keydown', onKey);
    cleanups.push(() => document.removeEventListener('keydown', onKey));
    setupCanvas();
    renderOrders();
    updateTicket();
    renderStatus();
  }

  function toggleHelp(force) {
    const open = force === undefined ? el.help.hidden : force;
    el.help.hidden = !open;
    el.helpBtn.setAttribute('aria-expanded', String(open));
    if (open) {
      const a = el.helpBtn.getBoundingClientRect();
      const wPop = el.help.offsetWidth;
      const leftAlign = a.right - wPop < 8;
      el.help.style.left = leftAlign ? '0' : 'auto';
      el.help.style.right = leftAlign ? 'auto' : '0';
    }
    if (open) el.help.querySelector('button').focus(); else if (force === false && el.help.contains(document.activeElement)) el.helpBtn.focus();
  }
  function confirmEnd() {
    return confirmDialog({ title: 'End the session now?', message: 'Your open orders are cancelled and the report is produced from what you traded so far.', confirmLabel: 'End session', danger: true });
  }

  // ---- WebSocket
  function connect() {
    closing = false;
    S.state = 'connecting';
    renderStatus();
    clear(el.banner);
    try {
      ws = new WebSocket(`ws://${location.host}/ws/arena/${encodeURIComponent(id)}`);
    } catch (e) { lost(e.message); return; }
    ws.addEventListener('message', (ev) => {
      let m;
      try { m = JSON.parse(ev.data); } catch { return; }
      onMessage(m);
    });
    let opened = false;
    ws.addEventListener('open', () => { opened = true; });
    ws.addEventListener('close', () => {
      if (closing || S.ended || destroyed) return;
      if (opened) { lost(); return; }
      // Never connected: find out whether the session still exists.
      get(`/api/arena/sessions/${encodeURIComponent(id)}`).then((info) => {
        if (destroyed) return;
        if (info.state === 'ended') { S.ended = true; showReport(info.report, info); } else lost('The market did not accept the connection. Try again in a moment.');
      }).catch((e) => {
        if (destroyed) return;
        if (e.status === 404) gone(); else lost(errorMessage(e));
      });
    });
    ws.addEventListener('error', () => { /* a close event follows */ });
  }
  function lost(detail) {
    S.state = 'offline';
    renderStatus();
    replace(el.banner, callout('warn', 'Connection to the market lost',
      h('p', { text: detail || 'The local server stopped sending updates. If it is still running, reconnecting picks the session up where it is now.' }),
      h('div', { class: 'row mt-8' }, button('Reconnect', { kind: 'primary', iconName: 'refresh', onClick: () => connect() }), h('a', { class: 'btn btn-ghost', href: '#/arena', text: 'Back to the lobby' }))));
  }
  function gone() {
    S.state = 'offline';
    renderStatus();
    el.endBtn.disabled = true;
    replace(el.banner, callout('bad', 'This session is no longer on the server',
      h('p', { text: 'The server may have restarted, and this session cannot continue. Finished sessions still appear on the leaderboard.' }),
      h('div', { class: 'row mt-8' }, h('a', { class: 'btn btn-primary', href: '#/arena', text: 'Start a new session' }))));
  }
  function send(msg) {
    if (!ws || ws.readyState !== 1) { toast('Not connected to the market.', 'bad'); return false; }
    ws.send(JSON.stringify(msg));
    return true;
  }

  function onMessage(m) {
    switch (m.type) {
      case 'hello':
        S.cfg = m.config || S.cfg;
        S.state = m.state || S.state;
        if (S.cfg) {
          if (S.cfg.scenario) el.title.textContent = `${SCEN_NAME[S.cfg.scenario] || S.cfg.scenario} market`;
          if (S.cfg.seed !== undefined && S.cfg.seed !== null) el.meta.textContent = `Seed ${S.cfg.seed}${S.cfg.forked_from ? ` · taken over at ${F.clock(S.cfg.forked_at)}` : ''}`;
          if (S.cfg.forked_from && !S.seeded) seedFromOrigin(S.cfg.forked_from, S.cfg.forked_at);
          if (S.cfg.forked_from && S.state !== 'running' && S.state !== 'ended' && !el.forkNote.firstChild) {
            replace(el.forkNote, callout('info', `Taking over at ${F.clock(S.cfg.forked_at)}`,
              h('p', { text: 'The same market, with your position and resting orders exactly as they were at that second. The clock waits for you: press Resume, or Space, when you are ready. Taking over is practice, so this session does not go on the leaderboard.' }),
              h('p', { class: 'mt-8' }, h('a', { href: `#/arena/replay/${encodeURIComponent(S.cfg.forked_from)}`, text: 'Watch the original session' }))));
          }
          const L = S.cfg.limits || {};
          el.qtyF.input.max = L.max_order_qty || 50;
          if (!sessionSettings(id)) rememberSession(id, { scenario: S.cfg.scenario, seed: S.cfg.seed, duration_s: S.cfg.duration_s });
        }
        renderStatus();
        updateTicket();
        break;
      case 'tick': onTick(m); break;
      case 'ack': onAck(m); break;
      case 'fill': onFill(m); break;
      case 'cancelled': {
        addFeed('info', `Cancelled order ${m.order_id}${m.qty ? `, ${F.plural(m.qty, 'lot')} unfilled` : ''}`, 'x');
        break;
      }
      case 'reject': {
        const fn = REJECT_TEXT[m.reason];
        const L = (S.cfg && S.cfg.limits) || {};
        const text = fn ? fn(L) : `Rejected (${m.reason || 'unknown reason'}).`;
        const p = m.client_id ? S.pending.get(m.client_id) : null;
        if (m.client_id) S.pending.delete(m.client_id);
        addFeed('reject', `Rejected: ${text}`, 'alert');
        if (p && p.from === 'ticket') replace(el.ticketErr, callout('bad', 'Order rejected', h('p', { text })));
        else toast(text, 'bad');
        break;
      }
      case 'end': onEnd(m.report); break;
      default: break;
    }
  }

  // A fork joins at its fork time, so the chart would start empty: fill in the
  // market and the player's fills before it from the original's replay.
  function seedFromOrigin(orig, T) {
    S.seeded = true;
    get(`/api/arena/history/${encodeURIComponent(orig)}/replay`, { signal: ctx.signal }).then((R) => {
      if (destroyed) return;
      const rep = R.report || {}, D = R.depth || {};
      const t = (rep.mid && rep.mid.t) || [], mid = (rep.mid && rep.mid.value) || [];
      const first = S.hist.length ? S.hist[0].t : Infinity;
      const pre = [];
      for (let i = 0; i < t.length && t[i] < Math.min(T, first); i++) {
        const b = D.bids && D.bids[i] && D.bids[i][0], a = D.asks && D.asks[i] && D.asks[i][0];
        pre.push({ t: t[i], mid: mid[i], bid: b ? b[0] : null, ask: a ? a[0] : null });
      }
      S.hist.unshift(...pre);
      const firstFill = S.fills.length ? S.fills[0].t : Infinity;
      S.fills.unshift(...(rep.fills_list || []).filter((f) => f.t <= T && f.t < firstFill)
        .map((f) => ({ t: f.t, side: f.side, price: f.price, qty: f.qty, liquidity: f.liquidity })));
      dirty = true;
    }).catch(() => { /* the chart simply starts at the fork */ });
  }

  function onTick(m) {
    if (typeof m.seq === 'number' && m.seq <= S.lastSeq) return;
    S.lastSeq = m.seq;
    S.t = m.t;
    S.state = m.state || S.state;
    S.remaining = m.remaining;
    S.speed = m.speed || S.speed;
    S.book = m.book || S.book;
    const bb = S.book.bids[0], ba = S.book.asks[0];
    S.mid = normMid(m.mid, bb, ba);
    S.you = m.you || S.you;
    S.bot = m.bot;
    S.hist.push({ t: m.t, mid: S.mid, bid: bb ? bb[0] : null, ask: ba ? ba[0] : null });
    if (S.hist.length > 40000) S.hist.splice(0, 10000);
    for (const tr of m.last_trades || []) S.trades.push({ t: tr[0], side: tr[1], price: tr[2], qty: tr[3] });
    if (S.trades.length > 8000) S.trades.splice(0, 2000);
    if (document.activeElement !== el.speedSel && Number(el.speedSel.value) !== S.speed) {
      const opt = [...el.speedSel.options].find((o) => Number(o.value) === S.speed);
      if (opt) el.speedSel.value = opt.value;
    }
    if (el.priceInput.value === '' && bb && ba) setTicketPrice(el.sideSeg.value() === 'buy' ? bb[0] : ba[0]);
    renderStatus();
    renderReadouts();
    renderLadder();
    renderOrders();
    updateTicket(true);
    dirty = true;
  }
  function normMid(mid, bb, ba) {
    if (typeof mid !== 'number') return bb && ba ? (bb[0] + ba[0]) / 2 : null;
    if (bb && ba) {
      const inTicks = (bb[0] + ba[0]) / 2;
      const ts = tick();
      if (Math.abs(mid - inTicks) > Math.abs(mid / ts - inTicks)) return mid / ts; // server sent currency
    }
    return mid;
  }
  function onAck(m) {
    const p = S.pending.get(m.client_id);
    if (p && p.from === 'ticket') clear(el.ticketErr);
    if (m.status === 'resting' || m.status === 'partial') {
      if (p && p.kind !== 'market') addFeed('info', `${p.side === 'buy' ? 'Bid' : 'Offer'} resting: ${F.plural(p.qty, 'lot')} at ${px(p.price)}${m.filled ? `, ${F.int(m.filled)} filled` : ''}`, 'check');
    } else if (m.status === 'cancelled' && p && p.kind === 'ioc') {
      addFeed('info', `Immediate-or-cancel order ${m.filled ? `filled ${F.int(m.filled)} of ${F.int(p.qty)}; rest` : 'found nothing at your price and was'} cancelled`, 'x');
    }
    if (m.status !== 'resting' && m.status !== 'partial') S.pending.delete(m.client_id);
  }
  function onFill(m) {
    S.fills.push({ t: m.t ?? S.t, side: m.side, price: m.price, qty: m.qty, liquidity: m.liquidity });
    const verb = m.side === 'buy' ? 'Bought' : 'Sold';
    const cfg = S.cfg || {};
    const feeNote = m.liquidity === 'maker' ? `maker, rebate ${F.num((cfg.maker_rebate_ticks ?? 0.2) * m.qty * tickValue(), 2)}` : `taker, fee ${F.num((cfg.taker_fee_ticks ?? 0.3) * m.qty * tickValue(), 2)}`;
    addFeed('fill', `${verb} ${F.plural(m.qty, 'lot')} at ${px(m.price)} (${feeNote})`, 'check', m.t);
    dirty = true;
  }

  function onEnd(report) {
    S.ended = true;
    S.state = 'ended';
    closing = true;
    if (ws) try { ws.close(); } catch { /* ignore */ }
    stopLoop();
    const pnl = report ? report.pnl : S.you.pnl;
    showReport(report, { id });
    let goLobby = false;
    const seeBtn = button('See the report', { kind: 'primary', onClick: () => m.close() });
    const lobbyBtn = button('Back to the lobby', { kind: 'ghost', onClick: () => { goLobby = true; m.close(); } });
    const m = openModal({
      title: 'Session over',
      content: [h('div', { class: 'stat-label', text: 'Your result' }),
        h('div', { class: `hero-value ${pnl < 0 ? 'neg' : 'pos'}`, text: F.signedMoney(pnl) }),
        report ? h('p', { class: 'mt-8', text: `${F.plural(report.fills, 'fill')}, ${F.int(report.volume)} lots traded, ${F.pct(report.maker_share, 0)} as maker.${report.bot ? ` The bot made ${F.signedMoney(report.bot.pnl)}.` : ''}` }) : null],
      actions: [lobbyBtn, seeBtn],
      onClose: () => { if (goLobby) ctx.navigate('#/arena'); },
    });
    seeBtn.focus();
  }

  function endSession() {
    if (!send({ type: 'control', action: 'end' })) {
      del(`/api/arena/sessions/${encodeURIComponent(id)}`).then(() => get(`/api/arena/sessions/${encodeURIComponent(id)}`)).then((info) => onEnd(info.report)).catch((e) => toast(errorMessage(e), 'bad'));
    }
  }
  function togglePause() {
    if (S.state === 'running') send({ type: 'control', action: 'pause' });
    else if (S.state === 'paused' || S.state === 'waiting') send({ type: 'control', action: 'resume' });
  }
  function flatten() { if (send({ type: 'flatten' })) addFeed('info', 'Flatten: cancelling orders and closing the position at market', 'flag'); }

  // ---- helpers for prices
  const tick = () => (S.cfg && S.cfg.tick_size) || 0.01;
  const lot = () => (S.cfg && S.cfg.lot_shares) || 100;
  const tickValue = () => tick() * lot();
  const dec = () => F.tickDecimals(tick());
  const px = (ticks) => (typeof ticks === 'number' ? F.num(ticks * tick(), dec()) : F.NA);
  function setTicketPrice(ticks) { el.priceInput.value = (ticks * tick()).toFixed(dec()); updateTicket(); }
  function ticketTicks() {
    const v = Number(String(el.priceInput.value).replace(/,/g, '').trim());
    if (!el.priceInput.value.trim() || !Number.isFinite(v) || v <= 0) return null;
    return Math.round(v / tick());
  }
  function bumpPrice(d) {
    const t0 = ticketTicks() ?? (S.book.bids[0] ? S.book.bids[0][0] : null);
    if (t0 === null) return;
    setTicketPrice(t0 + d);
  }
  function quote(which) {
    const bb = S.book.bids[0], ba = S.book.asks[0];
    if (which === 'bid' && bb) setTicketPrice(bb[0]);
    else if (which === 'ask' && ba) setTicketPrice(ba[0]);
    else if (which === 'mid' && bb && ba) setTicketPrice(Math.round((bb[0] + ba[0]) / 2));
  }

  // ---- ticket
  function updateTicket(fromTick) {
    if (!el.sendBtn) return;
    const side = el.sideSeg.value();
    const kind = el.kindF.value();
    const market = kind === 'market';
    el.priceInput.disabled = market;
    el.priceField.classList.toggle('is-disabled', market);
    el.kindHint.textContent = KIND_HINT[kind];
    const q = el.qtyF.value();
    const L = (S.cfg && S.cfg.limits) || { max_order_qty: 50, max_position: 100 };
    const t = ticketTicks();
    const bb = S.book.bids[0], ba = S.book.asks[0];
    if (!fromTick || document.activeElement !== el.sendBtn) {
      const qtxt = Number.isInteger(q) && q > 0 ? F.plural(q, 'lot') : 'lots';
      el.sendBtn.textContent = `${side === 'buy' ? 'Buy' : 'Sell'} ${qtxt}${market ? ' at market' : t ? ` at ${px(t)}` : ''}`;
    }
    el.sendBtn.className = `btn btn-block ${side === 'buy' ? 'btn-buy' : 'btn-sell'}`;
    let sub = '';
    if (!market && t && bb && ba) {
      const crosses = (side === 'buy' && t >= ba[0]) || (side === 'sell' && t <= bb[0]);
      const away = side === 'buy' ? bb[0] - t : t - ba[0];
      sub = crosses ? (kind === 'post_only' ? 'Crosses the spread: a post-only order would be rejected.' : 'Crosses the spread: trades now as taker.')
        : away === 0 ? `Joins the best ${side === 'buy' ? 'bid' : 'ask'}.` : away > 0 ? `${F.plural(away, 'tick')} behind the best ${side === 'buy' ? 'bid' : 'ask'}.` : `Improves the best ${side === 'buy' ? 'bid' : 'ask'} by ${F.plural(-away, 'tick')}.`;
    }
    el.priceSub.textContent = market ? 'Market orders take the best available price.' : sub;
    const pos = S.you.position || 0;
    el.qtySub.textContent = `1 lot = ${F.int(lot())} shares. Up to ${F.int(L.max_order_qty)} per order; position limit ±${F.int(L.max_position)}.${Number.isInteger(q) && q > 0 ? ` After a full fill: ${F.signedNum(pos + (side === 'buy' ? q : -q), 0)} lots.` : ''}`;
  }
  function submitTicket() {
    clear(el.ticketErr);
    el.priceField.classList.remove('invalid');
    const side = el.sideSeg.value();
    const kind = el.kindF.value();
    const L = (S.cfg && S.cfg.limits) || { max_order_qty: 50, max_position: 100, max_open_orders: 20 };
    el.qtyF.input.max = L.max_order_qty;
    if (!validateAll([el.qtyF])) return;
    const q = el.qtyF.value();
    let t = null;
    if (kind !== 'market') {
      t = ticketTicks();
      if (t === null) { el.priceErr.textContent = 'Enter a price above zero.'; el.priceField.classList.add('invalid'); el.priceInput.focus(); return; }
    }
    const after = (S.you.position || 0) + (side === 'buy' ? q : -q);
    if (Math.abs(after) > L.max_position) {
      el.ticketErr.appendChild(callout('bad', 'Over the position limit', h('p', { text: `A full fill would take your position to ${F.signedNum(after, 0)} lots; the limit is ±${F.int(L.max_position)}.` })));
      return;
    }
    placeOrder(side, kind, t, q, 'ticket');
  }
  function placeOrder(side, kind, ticks, qty, from) {
    if (S.ended) { toast('The session has ended.', 'bad'); return; }
    const client_id = `c${++S.cid}`;
    const msg = { type: 'order', client_id, side, kind, qty };
    if (kind !== 'market') msg.price = ticks;
    if (send(msg)) S.pending.set(client_id, { side, kind, price: ticks, qty, at: S.t, from });
  }
  function shortcutOrder(side, market) {
    const q = el.qtyF.value();
    const L = (S.cfg && S.cfg.limits) || { max_order_qty: 50 };
    if (!Number.isInteger(q) || q < 1 || q > L.max_order_qty) { toast(`Set a ticket quantity from 1 to ${L.max_order_qty} lots first.`, 'bad'); el.qtyF.input.focus(); return; }
    if (market) { placeOrder(side, 'market', null, q); return; }
    const lvl = side === 'buy' ? S.book.bids[0] : S.book.asks[0];
    if (!lvl) return;
    placeOrder(side, 'limit', lvl[0], q);
  }

  // ---- keyboard
  function onKey(e) {
    if (S.ended || !el.sendBtn) return;
    if (e.ctrlKey || e.metaKey || e.altKey) return;
    if (document.querySelector('dialog[open]')) return;
    const tg = e.target;
    const typing = tg && (tg.tagName === 'INPUT' || tg.tagName === 'SELECT' || tg.tagName === 'TEXTAREA' || tg.isContentEditable);
    if (e.key === 'Escape') {
      if (!el.help.hidden) { e.preventDefault(); toggleHelp(false); return; }
      if (typing) { tg.blur(); return; }
      e.preventDefault(); send({ type: 'cancel_all' }); return;
    }
    if (typing) return;
    const k = e.key;
    if (k === '?' ) { e.preventDefault(); toggleHelp(); return; }
    if (k === ' ' || k === 'Spacebar') { if (tg && (tg.tagName === 'BUTTON' || tg.tagName === 'A' || tg.getAttribute('role') === 'radio')) return; e.preventDefault(); togglePause(); return; }
    if (k === 'b' || k === 'B') { e.preventDefault(); shortcutOrder('buy', e.shiftKey); return; }
    if (k === 's' || k === 'S') { e.preventDefault(); shortcutOrder('sell', e.shiftKey); return; }
    if (k === 'f' || k === 'F') { e.preventDefault(); flatten(); return; }
    if (tg && tg.closest && tg.closest('.seg, .chart, [role=radiogroup]')) return;
    if (k === 'ArrowUp') { e.preventDefault(); bumpPrice(1); return; }
    if (k === 'ArrowDown') { e.preventDefault(); bumpPrice(-1); return; }
    if (k === 'ArrowLeft' || k === 'ArrowRight') {
      e.preventDefault();
      const q = el.qtyF.value() || 1;
      const L = (S.cfg && S.cfg.limits) || { max_order_qty: 50 };
      el.qtyF.set(Math.max(1, Math.min(L.max_order_qty, q + (k === 'ArrowRight' ? 1 : -1))));
      updateTicket();
    }
  }

  // ---- rendering
  function renderStatus() {
    if (!el.stateEl) return;
    const map = { connecting: ['neutral', 'Connecting'], waiting: ['neutral', 'Ready'], running: ['good', 'Live'], paused: ['warn', 'Paused'], ended: ['neutral', 'Ended'], offline: ['bad', 'Disconnected'] };
    const [tone, word] = map[S.state] || ['neutral', S.state];
    replace(el.stateEl, status(tone, word));
    if (S.state === 'running' && el.forkNote) clear(el.forkNote);
    const dur = (S.cfg && S.cfg.duration_s) || settings.duration_s || null;
    const rem = S.remaining ?? (dur !== null ? dur - S.t : null);
    el.clockTime.textContent = rem !== null ? F.clock(Math.max(0, rem)) : '—:—';
    const frac = dur ? Math.min(1, Math.max(0, S.t / dur)) : 0;
    el.clockFill.style.width = `${(frac * 100).toFixed(1)}%`;
    el.clockTrack.setAttribute('aria-valuenow', String(Math.round(frac * 100)));
    const paused = S.state === 'paused' || S.state === 'waiting';
    const label = paused ? (S.state === 'waiting' ? 'Start' : 'Resume') : 'Pause';
    if (el.pauseBtn.dataset.label !== label) {
      el.pauseBtn.dataset.label = label;
      replace(el.pauseBtn, icon(paused ? 'play' : 'pause'), h('span', { text: label }));
    }
    const live = S.state === 'running' || S.state === 'paused' || S.state === 'waiting';
    el.pauseBtn.disabled = !live;
    el.speedSel.disabled = !live;
  }
  function setRO(r, text, tone, sub) {
    if (r.v.textContent !== text) r.v.textContent = text;
    r.v.className = `ro-value${tone ? ` ${tone}` : ''}`;
    if (sub !== undefined && r.s.textContent !== sub) r.s.textContent = sub;
  }
  function renderReadouts() {
    const y = S.you;
    const L = (S.cfg && S.cfg.limits) || {};
    const R = el.R;
    const near = L.max_position && Math.abs(y.position) >= 0.8 * L.max_position;
    setRO(R.pos, `${F.signedNum(y.position, 0)} ${Math.abs(y.position) === 1 ? 'lot' : 'lots'}`, near ? 'warn' : null, near ? `Near the ±${F.int(L.max_position)} limit` : y.position ? (y.position > 0 ? 'Long' : 'Short') : 'Flat');
    setRO(R.pnl, F.signedMoney(y.pnl), y.pnl > 0 ? 'pos' : y.pnl < 0 ? 'neg' : null);
    setRO(R.cash, F.signedMoney(y.cash), null, 'From trades, after fees');
    setRO(R.fees, F.signedMoney(-y.fees), null, y.fees <= 0 ? 'Rebates exceed fees' : 'Fees exceed rebates');
    setRO(R.vol, F.int(y.volume), null);
    if (S.bot) setRO(R.bot, F.signedMoney(S.bot.pnl), S.bot.pnl > 0 ? 'pos' : S.bot.pnl < 0 ? 'neg' : null, `Position ${F.signedNum(S.bot.position, 0)} ${Math.abs(S.bot.position) === 1 ? 'lot' : 'lots'}`);
    else setRO(R.bot, 'No bot', null, 'Off for this session');
  }
  function renderLadder() {
    const { asks, bids } = S.book;
    const mine = new Map();
    for (const o of S.you.orders || []) {
      const k = `${o.side}:${o.price}`;
      mine.set(k, (mine.get(k) || 0) + (o.qty - (o.filled || 0)));
    }
    const maxQ = Math.max(1, ...asks.map((x) => x[1]), ...bids.map((x) => x[1]));
    const tt = ticketTicks();
    const paint = (rows, lv, side) => {
      for (let i = 0; i < 10; i++) {
        const r = rows[i];
        const L = lv[i];
        if (!L) { r.tr.dataset.price = ''; r.px.textContent = ''; r.qty.textContent = ''; r.depth.style.width = '0'; clear(r.tag); r.tr.classList.remove('ticket-price'); r.pxBtn.removeAttribute('aria-label'); continue; }
        const [p, q] = L;
        if (r.tr.dataset.price !== String(p)) { r.tr.dataset.price = String(p); r.px.textContent = px(p); r.pxBtn.setAttribute('aria-label', `Use ${px(p)} in the ticket`); }
        r.qty.textContent = F.int(q);
        r.depth.style.width = `${Math.round((q / maxQ) * 100)}%`;
        r.tr.classList.toggle('ticket-price', tt === p);
        const m = mine.get(`${side === 'ask' ? 'sell' : 'buy'}:${p}`);
        const botHere = S.bot && (side === 'bid' ? S.bot.bid === p : S.bot.ask === p);
        const key = `${m || 0}|${botHere ? 1 : 0}`;
        if (r.tag.dataset.k !== key) {
          r.tag.dataset.k = key;
          replace(r.tag, m ? h('span', { class: 'mine', title: 'Your resting quantity', text: `You ${F.int(m)}` }) : null, botHere ? h('span', { class: 'botq', title: 'The bot quotes here', text: 'Bot' }) : null);
        }
      }
    };
    paint(el.ladderRows.asks, asks, 'ask');
    paint(el.ladderRows.bids, bids, 'bid');
    if (asks[0] && bids[0]) {
      const sp = asks[0][0] - bids[0][0];
      el.spreadCell.textContent = `Spread ${F.plural(sp, 'tick')} · mid ${F.num(S.mid * tick(), dec() + 1)}`;
    }
  }
  let ordersKey = '';
  function renderOrders() {
    const orders = (S.you.orders || []).slice().sort((a, b) => (a.side === b.side ? b.price - a.price : a.side === 'sell' ? -1 : 1));
    const key = JSON.stringify(orders.map((o) => [o.id, o.price, o.qty, o.filled]));
    if (key === ordersKey && el.ordersHost.firstChild) return;
    ordersKey = key;
    if (!orders.length) { replace(el.ordersHost, h('p', { class: 'muted', text: 'No open orders. Use the ticket, or press B to bid and S to offer at the best prices.' })); return; }
    const focusedId = document.activeElement && document.activeElement.dataset ? document.activeElement.dataset.oid : null;
    replace(el.ordersHost, table([
      { key: 'side', label: 'Side', render: (o) => h('span', { class: `tag ${o.side === 'buy' ? 'tag-buy' : 'tag-sell'}`, text: o.side === 'buy' ? 'Bid' : 'Offer' }) },
      { key: 'price', label: 'Price', num: true, render: (o) => px(o.price) },
      { key: 'qty', label: 'Lots', num: true, render: (o) => `${F.int(o.qty - (o.filled || 0))}${o.filled ? ` of ${F.int(o.qty)}` : ''}` },
      { key: 'x', label: '', render: (o) => h('button', { type: 'button', class: 'btn btn-compact', dataset: { oid: String(o.id) }, 'aria-label': `Cancel ${o.side === 'buy' ? 'bid' : 'offer'} at ${px(o.price)}`, on: { click: () => send({ type: 'cancel', order_id: o.id }) } }, 'Cancel') },
    ], orders, { compact: true }));
    if (focusedId) { const b = el.ordersHost.querySelector(`[data-oid="${focusedId}"]`); if (b) b.focus(); }
  }
  function addFeed(kind, text, iconName, t) {
    const li = h('li', { class: `f-${kind}` }, icon(iconName), h('span', { text }), h('span', { class: 'feed-t', text: F.clock(t ?? S.t) }));
    el.feed.prepend(li);
    while (el.feed.children.length > 60) el.feed.lastChild.remove();
  }

  // ---- canvas chart
  let C = null;
  function setupCanvas() {
    const canvas = el.canvas;
    const ctx2 = canvas.getContext('2d');
    C = { canvas, ctx: ctx2, w: 0, h: 0, dpr: 1, colors: null, hover: null, geo: null };
    const readColors = () => {
      C.fontFamily = getComputedStyle(document.body).getPropertyValue('--font-mono').trim() || 'ui-monospace, monospace';
      C.colors = resolveColors({ text: 'var(--text)', text2: 'var(--text-2)', text3: 'var(--text-3)', grid: 'var(--grid)', line: 'var(--line-2)', s1: 'var(--s1)', s2: 'var(--s2)', own: 'var(--own)', other: 'var(--other)', card: 'var(--card)', bad: 'var(--bad)' });
      dirty = true;
    };
    readColors();
    const onTheme = () => requestAnimationFrame(readColors);
    window.addEventListener('qmd:theme', onTheme);
    const mq = window.matchMedia('(prefers-color-scheme: dark)');
    mq.addEventListener('change', onTheme);
    cleanups.push(() => { window.removeEventListener('qmd:theme', onTheme); mq.removeEventListener('change', onTheme); });
    const ro = new ResizeObserver(() => sizeCanvas());
    ro.observe(canvas.parentElement);
    cleanups.push(() => ro.disconnect());
    sizeCanvas();
    canvas.addEventListener('pointermove', (e) => { const r = canvas.getBoundingClientRect(); C.hover = { x: e.clientX - r.left, y: e.clientY - r.top }; dirty = true; });
    canvas.addEventListener('pointerleave', () => { C.hover = null; el.tipEl.style.display = 'none'; dirty = true; });
    const loop = () => { if (destroyed) return; if (dirty) { dirty = false; draw(); } raf = requestAnimationFrame(loop); };
    raf = requestAnimationFrame(loop);
  }
  function stopLoop() { if (raf) cancelAnimationFrame(raf); raf = 0; }
  function sizeCanvas() {
    const box = C.canvas.parentElement.getBoundingClientRect();
    const dpr = Math.min(3, window.devicePixelRatio || 1);
    C.w = Math.max(10, Math.floor(box.width));
    C.h = Math.max(10, Math.floor(box.height));
    C.dpr = dpr;
    C.canvas.width = Math.round(C.w * dpr);
    C.canvas.height = Math.round(C.h * dpr);
    dirty = true;
  }
  function alpha(color, a) {
    const m = /rgba?\(([^)]+)\)/.exec(color || '');
    if (!m) return color;
    const [r, g, b] = m[1].split(/[ ,/]+/).filter(Boolean).map(Number);
    return `rgba(${r}, ${g}, ${b}, ${a})`;
  }
  function draw() {
    const { ctx: g, w: W, h: H, dpr } = C;
    const col = C.colors;
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, W, H);
    const font = (size, weight = 400) => `${weight} ${size}px ${C.fontFamily}`;
    g.font = font(12);
    if (!S.hist.length) {
      g.fillStyle = col.text3;
      g.textAlign = 'center';
      g.fillText(S.state === 'offline' ? 'Disconnected' : 'Waiting for the market to open', W / 2, H / 2);
      return;
    }
    const win = el.winSeg.value();
    const tNow = S.hist[S.hist.length - 1].t;
    const first = S.hist[0].t;
    const W0 = win === 'all' ? Math.max(10, tNow - first) : Number(win);
    // Fill from the left until the window is full, then scroll.
    const t0 = tNow - first < W0 ? first : tNow - W0;
    const t1 = tNow - first < W0 ? first + W0 : tNow;
    const tMin = t0;
    // visible history (binary search for the start)
    let lo = 0, hi = S.hist.length - 1;
    while (lo < hi) { const m = (lo + hi) >> 1; if (S.hist[m].t < tMin) lo = m + 1; else hi = m; }
    const vis = S.hist.slice(Math.max(0, lo - 1));
    let yMin = Infinity, yMax = -Infinity;
    for (const p of vis) { for (const v of [p.bid, p.ask, p.mid]) if (typeof v === 'number') { if (v < yMin) yMin = v; if (v > yMax) yMax = v; } }
    for (const o of S.you.orders || []) { if (o.price < yMin - 15 || o.price > yMax + 15) continue; yMin = Math.min(yMin, o.price); yMax = Math.max(yMax, o.price); }
    if (yMax - yMin < 6) { const c = (yMax + yMin) / 2; yMin = c - 3; yMax = c + 3; }
    const pad = (yMax - yMin) * 0.08 + 0.5;
    yMin -= pad; yMax += pad;
    const ts = tick();
    const ys = niceScale(yMin * ts, yMax * ts, Math.max(3, Math.floor(H / 60)), false);
    const yLabels = ys.ticks.map((v) => F.num(v, dec()));
    g.font = font(12, 600);
    const mr = Math.ceil(Math.max(...yLabels.map((s) => g.measureText(s).width), g.measureText(F.num(yMax * ts, dec())).width) + 22);
    g.font = font(12);
    const ml = 8, mt = 10, mb = 24;
    const pw = W - ml - mr, ph = H - mt - mb;
    const sx = (t) => ml + ((t - t0) / Math.max(1e-9, t1 - t0)) * pw;
    const sy = (ticks) => mt + (1 - (ticks * ts - yMin * ts) / ((yMax - yMin) * ts)) * ph;
    C.geo = { sx, sy, t0, t1, ml, mr, mt, pw, ph, yMin, yMax };
    // grid
    g.lineWidth = 1;
    g.strokeStyle = col.grid;
    g.fillStyle = col.text3;
    g.textAlign = 'left';
    g.textBaseline = 'middle';
    ys.ticks.forEach((v, i) => {
      const y = Math.round(sy(v / ts)) + 0.5;
      if (y < mt - 1 || y > mt + ph + 1) return;
      g.beginPath(); g.moveTo(ml, y); g.lineTo(ml + pw, y); g.stroke();
      g.fillText(yLabels[i], ml + pw + 8, y);
    });
    // time ticks
    const span = t1 - t0;
    const step = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800].find((s) => span / s <= Math.max(2, Math.floor(pw / 90))) || 3600;
    g.textAlign = 'center';
    g.textBaseline = 'alphabetic';
    for (let tt = Math.ceil(t0 / step) * step; tt <= t1 + 1e-9; tt += step) {
      if (tt < 0) continue;
      const x = Math.round(sx(tt)) + 0.5;
      g.strokeStyle = col.grid;
      g.beginPath(); g.moveTo(x, mt); g.lineTo(x, mt + ph); g.stroke();
      g.fillStyle = col.text3;
      g.fillText(F.clock(tt), x, H - 6);
    }
    g.save();
    g.beginPath(); g.rect(ml, mt, pw, ph); g.clip();
    // spread band
    g.beginPath();
    let started = false;
    for (const p of vis) { if (typeof p.ask !== 'number') continue; const x = sx(p.t), y = sy(p.ask); if (!started) { g.moveTo(x, y); started = true; } else g.lineTo(x, y); }
    for (let i = vis.length - 1; i >= 0; i--) { const p = vis[i]; if (typeof p.bid !== 'number') continue; g.lineTo(sx(p.t), sy(p.bid)); }
    g.closePath();
    g.fillStyle = alpha(col.other, 0.18);
    g.fill();
    // bid/ask edges
    const pathOf = (key, color, width) => {
      g.beginPath();
      let s0 = false;
      for (const p of vis) { const v = p[key]; if (typeof v !== 'number') { s0 = false; continue; } const x = sx(p.t), y = sy(v); if (!s0) { g.moveTo(x, y); s0 = true; } else g.lineTo(x, y); }
      g.strokeStyle = color; g.lineWidth = width; g.lineJoin = 'round'; g.stroke();
    };
    pathOf('bid', alpha(col.s1, 0.55), 1);
    pathOf('ask', alpha(col.s2, 0.55), 1);
    pathOf('mid', col.text, 2);
    // trades
    let ti = S.trades.length - 1;
    while (ti > 0 && S.trades[ti - 1].t >= t0) ti--;
    for (let i = Math.max(0, ti); i < S.trades.length; i++) {
      const tr = S.trades[i];
      if (tr.t < t0) continue;
      const x = sx(tr.t), y = sy(tr.price);
      const r = Math.min(9, 2.5 + Math.sqrt(tr.qty) * 1.3);
      g.beginPath(); g.arc(x, y, r, 0, Math.PI * 2);
      g.fillStyle = alpha(tr.side > 0 ? col.s2 : col.s1, 0.75);
      g.fill();
      g.lineWidth = 1; g.strokeStyle = col.card; g.stroke();
    }
    // own resting orders
    g.setLineDash([5, 4]);
    g.lineWidth = 1.5;
    for (const o of S.you.orders || []) {
      const y = Math.round(sy(o.price)) + 0.5;
      g.strokeStyle = col.own;
      g.beginPath(); g.moveTo(ml, y); g.lineTo(ml + pw, y); g.stroke();
    }
    g.setLineDash([]);
    // own fills
    for (const f of S.fills) {
      if (f.t < t0) continue;
      const x = sx(f.t), y = sy(f.price);
      const up = f.side === 'buy';
      const s = 7;
      g.beginPath();
      if (up) { g.moveTo(x, y - s); g.lineTo(x + s, y + s * 0.8); g.lineTo(x - s, y + s * 0.8); } else { g.moveTo(x, y + s); g.lineTo(x + s, y - s * 0.8); g.lineTo(x - s, y - s * 0.8); }
      g.closePath();
      g.fillStyle = col.own; g.fill();
      g.lineWidth = 2; g.strokeStyle = col.card; g.stroke();
    }
    g.restore();
    // labels for own orders on the axis
    g.font = font(12, 600);
    g.textBaseline = 'middle';
    g.textAlign = 'left';
    const pill = (y, text, bg, fg) => {
      const tw = g.measureText(text).width;
      const x = ml + pw + 4, hgt = 18;
      g.fillStyle = bg;
      roundRect(g, x, y - hgt / 2, Math.min(mr - 6, tw + 8), hgt, 4); g.fill();
      g.fillStyle = fg; g.fillText(text, x + 4, y);
    };
    const last = S.hist[S.hist.length - 1];
    if (typeof last.mid === 'number') pill(sy(last.mid), F.num(last.mid * ts, dec()), col.text, col.card);
    for (const o of S.you.orders || []) { const y = sy(o.price); if (y > mt && y < mt + ph) pill(y, px(o.price), col.own, '#fff'); }
    // hover
    if (C.hover && C.hover.x >= ml && C.hover.x <= ml + pw) {
      const th = t0 + ((C.hover.x - ml) / pw) * (t1 - t0);
      let a = 0, b = vis.length - 1;
      while (a < b) { const m = (a + b) >> 1; if (vis[m].t < th) a = m + 1; else b = m; }
      const p = vis[a];
      if (p) {
        const x = Math.round(sx(p.t)) + 0.5;
        g.strokeStyle = col.text3; g.lineWidth = 1;
        g.beginPath(); g.moveTo(x, mt); g.lineTo(x, mt + ph); g.stroke();
        const tip = el.tipEl;
        replace(tip, h('div', { class: 'tip-head', text: `Time ${F.clock(p.t)}` }),
          h('div', { class: 'tip-row' }, h('span', { class: 'tip-key', text: 'Mid' }), h('b', { text: F.num(p.mid * ts, dec() + 1) })),
          h('div', { class: 'tip-row' }, h('span', { class: 'tip-key', text: 'Bid' }), h('b', { text: px(p.bid) })),
          h('div', { class: 'tip-row' }, h('span', { class: 'tip-key', text: 'Ask' }), h('b', { text: px(p.ask) })));
        tip.style.display = 'block';
        const tw2 = tip.offsetWidth;
        tip.style.left = `${Math.min(W - tw2 - 4, Math.max(4, x + 12 + tw2 > ml + pw ? x - tw2 - 12 : x + 12))}px`;
        tip.style.top = `${mt + 8}px`;
      }
    }
  }
  function roundRect(g, x, y, w, hgt, r) {
    g.beginPath();
    g.moveTo(x + r, y); g.lineTo(x + w - r, y); g.quadraticCurveTo(x + w, y, x + w, y + r);
    g.lineTo(x + w, y + hgt - r); g.quadraticCurveTo(x + w, y + hgt, x + w - r, y + hgt);
    g.lineTo(x + r, y + hgt); g.quadraticCurveTo(x, y + hgt, x, y + hgt - r);
    g.lineTo(x, y + r); g.quadraticCurveTo(x, y, x + r, y); g.closePath();
  }

  // ---- report
  function showReport(report, info) {
    stopLoop();
    for (const c of cleanups.splice(0)) c();
    clear(wrap);
    ctx.setTitle('Session report');
    const cfg = S.cfg || {};
    const sset = sessionSettings(id) || {};
    const scenario = cfg.scenario || sset.scenario;
    const seed = cfg.seed ?? sset.seed;
    const metaBits = [badge('Simulated market', 'badge-synth')];
    if (scenario) metaBits.push(badge(`${SCEN_NAME[scenario] || scenario} market`));
    if (seed !== undefined && seed !== null) metaBits.push(badge(`Seed ${seed}`));
    if (cfg.forked_from) metaBits.push(badge(`Taken over at ${F.clock(cfg.forked_at)}`));
    const again = (sameSeed) => {
      const next = { scenario: scenario || 'normal' };
      if (sset.duration_s || cfg.duration_s) next.duration_s = sset.duration_s || cfg.duration_s;
      if (sset.speed) next.speed = sset.speed;
      if (sset.bot !== undefined) next.bot = sset.bot;
      next.seed = sameSeed ? seed : null;
      prefs.set('qmd.arena.next', next);
      ctx.navigate('#/arena');
    };
    wrap.appendChild(pageHead({
      title: 'Session report', sub: 'How your trading went, and what the hidden fair value was doing while you traded.', meta: metaBits,
      actions: [button('Play again', { kind: 'primary', iconName: 'play', onClick: () => again(false) }),
        h('a', { class: 'btn', href: `#/arena/replay/${encodeURIComponent(id)}`, title: 'Watch the session again, second by second' }, icon('play'), h('span', { text: 'Watch the replay' })),
        seed !== undefined && seed !== null ? button('Same market again', { iconName: 'refresh', onClick: () => again(true), title: 'A new session with the same seed' }) : null,
        h('a', { class: 'btn btn-ghost', href: '#/arena', text: 'Lobby' })].filter(Boolean),
    }));
    if (!report) { wrap.appendChild(card({ body: [emptyState({ title: 'No report for this session', message: 'The session ended before any report was produced.' })] })); return; }
    const r = report;
    const ts = tick();
    const mk = r.markouts || {};
    wrap.appendChild(h('div', { class: 'stats' },
      stat({ label: 'Profit and loss', value: F.signedMoney(r.pnl), tone: r.pnl > 0 ? 'good' : r.pnl < 0 ? 'bad' : null, means: 'After fees and rebates, marked to the final mid.' }),
      stat({ label: 'Fills', value: F.int(r.fills), sub: `${F.int(r.volume)} lots traded` }),
      stat({ label: 'Maker share', value: F.pct(r.maker_share, 0), means: 'Share of your volume from resting orders, which earn the rebate.' }),
      stat({ label: 'Average edge', value: `${F.signedNum(r.edge_ticks, 2)} ticks`, means: 'Distance from the mid at each fill, in your favour. Positive means you bought below or sold above the mid.' }),
      stat({ label: 'Largest position', value: F.plural(r.max_abs_position, 'lot') }),
      stat({ label: 'Worst drawdown', value: F.money(Math.abs(r.max_drawdown || 0)), tone: Math.abs(r.max_drawdown || 0) > 0 ? 'bad' : null, means: 'Biggest fall in profit from a previous high.' })));
    if (cfg.forked_from) {
      // Everything before the fork is shared, so the difference is what the new decisions made.
      const cmp = h('div', { class: 'mt-16', 'aria-live': 'polite' });
      wrap.appendChild(cmp);
      get(`/api/arena/history/${encodeURIComponent(cfg.forked_from)}`, { signal: ctx.signal }).then((o) => {
        const d = Math.round((r.pnl - o.pnl) * 100) / 100;
        const verdict = d > 0 ? `${F.money(d)} better than the original` : d < 0 ? `${F.money(-d)} worse than the original` : 'the same as the original';
        replace(cmp, callout(d > 0 ? 'good' : d < 0 ? 'warn' : 'info', 'Against the original session',
          h('p', { text: `In the original you finished at ${F.signedMoney(o.pnl)} from ${F.plural(o.fills, 'fill')}. Taking over at ${F.clock(cfg.forked_at)}, with the same market and the same start, you finished at ${F.signedMoney(r.pnl)}: ${verdict}.` }),
          h('p', { class: 'mt-8' }, h('a', { href: `#/arena/replay/${encodeURIComponent(cfg.forked_from)}`, text: 'Watch the original' }))));
      }).catch((e) => {
        if (isAbort(e)) return;
        replace(cmp, callout('info', 'The original session is no longer recorded', h('p', { text: 'Its recording was deleted or replaced by newer sessions, so there is nothing to compare with.' })));
      });
    }
    const mkHost = h('div'), fvHost = h('div');
    const mk5 = mk['5'];
    wrap.appendChild(h('div', { class: 'grid cols-side' },
      card({
        title: 'Markouts', sub: 'How far the mid moved in your favour after your fills, in ticks per lot.', body: [mkHost,
          h('p', { class: 'mt-12', text: typeof mk5 === 'number' && mk5 < 0
            ? 'Negative markouts mean the price tended to move against you right after you traded: the other side often knew more than you. That is adverse selection.'
            : 'Positive markouts mean the price tended to move your way after you traded: your fills were not picked off by informed traders on average.' })],
      }),
      card({ title: 'Fair value and the mid', sub: 'The hidden fair value the informed traders saw, against the mid price everyone saw. Triangles are your fills.', body: [fvHost] })));
    columnChart(mkHost, {
      categories: ['1 s', '5 s', '30 s'], height: 240, yFormat: (v) => F.signedNum(v, 2),
      series: [{ name: 'Markout', values: [mk['1'], mk['5'], mk['30']], clsFor: (v) => (v >= 0 ? 'c-own' : 'c-bad') }],
      ariaLabel: 'Average markout at 1, 5 and 30 seconds after fills',
    });
    // Unit check: report prices are ticks per the protocol; convert if they look like currency.
    const fills = r.fills_list || [];
    const fvT = (r.fair_value && r.fair_value.t) || [], fvV = (r.fair_value && r.fair_value.value) || [];
    const mT = (r.mid && r.mid.t) || [], mV = (r.mid && r.mid.value) || [];
    const med = (a) => { const b = a.filter((x) => typeof x === 'number').slice().sort((x, y) => x - y); return b.length ? b[b.length >> 1] : null; };
    const ref = med(fills.map((f) => f.price)) ?? S.mid;
    const mm = med(mV);
    const toCur = (v) => v * ts;
    const curveIsCurrency = ref && mm && Math.abs(mm - ref * ts) < Math.abs(mm - ref);
    const cv = (v) => (curveIsCurrency ? v : toCur(v));
    lineChart(fvHost, {
      xType: 'number', height: 300, xFormat: (v) => F.clock(v), tipX: (v) => `Time ${F.clock(v)}`, yFormat: (v) => F.num(v, dec()),
      series: [
        { name: 'Mid', x: mT, y: mV.map(cv), cls: 'c-s1', fmt: (v) => F.num(v, dec() + 1) },
        { name: 'Fair value', x: fvT, y: fvV.map(cv), cls: 'c-s2', fmt: (v) => F.num(v, dec() + 1) },
      ],
      points: [
        { name: 'Your buys', cls: 'c-own', shape: 'up', r: 6, data: fills.filter((f) => f.side === 'buy').map((f) => ({ x: f.t, y: toCur(f.price), tip: [`Bought ${F.plural(f.qty, 'lot')}`, `at ${F.num(toCur(f.price), dec())}`, `${f.liquidity}, ${F.clock(f.t)}`] })) },
        { name: 'Your sells', cls: 'c-own', shape: 'down', r: 6, data: fills.filter((f) => f.side === 'sell').map((f) => ({ x: f.t, y: toCur(f.price), tip: [`Sold ${F.plural(f.qty, 'lot')}`, `at ${F.num(toCur(f.price), dec())}`, `${f.liquidity}, ${F.clock(f.t)}`] })) },
      ],
      legend: true, xLabel: 'Market time', ariaLabel: 'Fair value and mid price over the session with your fills',
    });
    const side = [];
    if (r.bot) {
      const diff = r.pnl - r.bot.pnl;
      side.push(card({
        title: 'You and the bot', body: [
          table([
            { key: 'who', label: '' },
            { key: 'pnl', label: 'Profit', num: true, render: (x) => h('span', { class: x.pnl < 0 ? 'neg' : 'pos', text: F.signedMoney(x.pnl) }) },
            { key: 'fills', label: 'Fills', num: true, format: F.int },
          ], [{ who: 'You', pnl: r.pnl, fills: r.fills }, { who: 'Market-making bot', pnl: r.bot.pnl, fills: r.bot.fills }], { compact: true }),
          h('p', { class: 'mt-12', text: diff >= 0 ? `You finished ${F.money(Math.abs(diff))} ahead of the bot.` : `The bot finished ${F.money(Math.abs(diff))} ahead. It quotes both sides all session around a short-term fair-value forecast, with GLFT spreads skewed to shed inventory.` })],
      }));
    }
    const ins = r.insights || [];
    side.push(card({ title: 'What to try next', body: ins.length ? [h('ul', { class: 'insights' }, ins.map((t) => h('li', null, icon('info'), h('span', { text: t }))))] : [h('p', { class: 'muted', text: 'No specific feedback for this session.' })] }));
    wrap.appendChild(h('div', { class: 'grid cols-2' }, ...side));
    if (fills.length) {
      wrap.appendChild(h('details', { class: 'card mt-16 details-card' }, h('summary', { text: `All ${F.plural(fills.length, 'fill')}` }),
        h('div', { class: 'mt-12' }, table([
          { key: 't', label: 'Time', num: true, format: F.clock },
          { key: 'side', label: 'Side', render: (f) => h('span', { class: `tag ${f.side === 'buy' ? 'tag-buy' : 'tag-sell'}`, text: f.side === 'buy' ? 'Buy' : 'Sell' }) },
          { key: 'price', label: 'Price', num: true, render: (f) => F.num(toCur(f.price), dec()) },
          { key: 'qty', label: 'Lots', num: true, format: F.int },
          { key: 'liquidity', label: 'Liquidity', format: (v) => (v === 'maker' ? 'Maker' : 'Taker') },
        ], fills, { compact: true }))));
    }
  }

  return {
    destroy() {
      destroyed = true;
      closing = true;
      stopLoop();
      if (ws) try { ws.close(); } catch { /* ignore */ }
      for (const c of cleanups.splice(0)) c();
    },
  };
}
