// Arena replay: a recorded session rebuilt by the server from its seed and the stamped
// messages the player sent (GET /api/arena/history/:id/replay), with a scrubber over the
// session, the order book at every second, the account path and each fill's markout.

import { get, post, del, errorMessage, isAbort } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, icon, table, callout, stat, segmented, prefs, badge,
  loadingState, errorState, emptyState, confirmDialog, toast,
} from '../ui.js';
import { lineChart } from '../charts.js';
import * as F from '../fmt.js';

const SCEN_NAME = { calm: 'Calm', normal: 'Normal', volatile: 'Volatile', news: 'News' };
export const END_TEXT = {
  completed: 'Finished',
  player: 'Ended early',
  deleted: 'Stopped',
  abandoned: 'Left unattended',
  shutdown: 'Server stopped',
};
const SPEEDS = [1, 4, 16];

/** Recent sessions for the lobby: a table with a Replay button per row. */
export function historyCard(ctx) {
  const host = h('div');
  const el = card({
    title: 'Your recent sessions',
    sub: 'Every session is recorded as its seed and the orders you sent. A replay rebuilds it exactly, second by second.',
    body: [host],
  });
  replace(host, loadingState('Loading sessions'));
  get('/api/arena/history', { signal: ctx.signal }).then((r) => {
    const rows = r.sessions || [];
    if (!rows.length) { replace(host, emptyState({ title: 'No recorded sessions yet', message: 'Sessions appear here when they end, ready to replay.', iconName: 'play' })); return; }
    const show = (n) => replace(host, table([
      { key: 'ended_at', label: 'Played', format: (v) => (v ? F.dateTime(v) : F.NA) },
      { key: 'player', label: 'Player' },
      { key: 'scenario', label: 'Market', format: (v) => SCEN_NAME[v] || v },
      { key: 'end_t', label: 'Length', num: true, render: (x) => `${F.clock(x.end_t)} of ${F.clock(x.duration_s)}` },
      { key: 'reason', label: 'Outcome', render: (x) => (x.forked_from
        ? h('span', null, END_TEXT[x.reason] || x.reason, h('span', { class: 'fine muted', text: ` · taken over at ${F.clock(x.forked_at)}` }))
        : END_TEXT[x.reason] || x.reason) },
      { key: 'pnl', label: 'Profit', num: true, render: (x) => h('span', { class: x.pnl < 0 ? 'neg' : x.pnl > 0 ? 'pos' : null, text: F.signedMoney(x.pnl) }) },
      { key: 'fills', label: 'Fills', num: true, format: F.int },
      { key: 'id', label: 'Replay', render: (x) => (x.replayable
        ? h('a', { class: 'btn btn-compact', href: `#/arena/replay/${encodeURIComponent(x.id)}`, 'aria-label': `Replay the ${SCEN_NAME[x.scenario] || x.scenario} session played ${x.ended_at ? F.dateTime(x.ended_at) : ''}`, text: 'Replay' })
        : h('span', { class: 'muted', title: 'Too many messages were sent to record this session in full', text: 'Not recorded' })) },
    ], rows.slice(0, n), { compact: true }), rows.length > n
      ? h('div', { class: 'mt-12' }, button(`Show all ${F.int(rows.length)}`, { cls: 'btn-compact', onClick: () => show(rows.length) }))
      : null);
    show(10);
  }).catch((e) => { if (!isAbort(e)) replace(host, errorState(e, null, 'Recorded sessions could not be loaded')); });
  return el;
}

/** The replay page for one recorded session. Returns { destroy }. */
export function replayView(page, ctx, id) {
  let destroyed = false;
  let raf = 0;
  let cleanup = null;
  const wrap = h('div');
  page.appendChild(wrap);
  replace(wrap, loadingState('Rebuilding the session from its record'));
  ctx.setTitle('Replay');

  const load = (retry) => get(`/api/arena/history/${encodeURIComponent(id)}/replay`, { signal: ctx.signal }).then((r) => {
    if (!destroyed) render(r);
  }).catch((e) => {
    if (destroyed || isAbort(e)) return;
    // A session that has only just ended may still be being written.
    if (retry && e && e.status === 404) { setTimeout(() => { if (!destroyed) load(false); }, 600); return; }
    clear(wrap);
    wrap.appendChild(pageHead({ title: 'Replay', sub: 'A recorded Arena session, rebuilt from its seed and your orders.', actions: [h('a', { class: 'btn', href: '#/arena', text: 'Lobby' })] }));
    if (e && e.status === 404) {
      wrap.appendChild(card({ body: [emptyState({ title: 'This recording is not available', message: 'It may have been deleted, or replaced by newer sessions: the 100 most recent are kept.', action: h('a', { class: 'btn', href: '#/arena', text: 'Back to the lobby' }) })] }));
    } else if (e && e.status === 409) {
      wrap.appendChild(callout('warn', 'This session cannot be replayed', h('p', { text: errorMessage(e) })));
    } else {
      wrap.appendChild(card({ body: [errorState(e, () => { replace(wrap, loadingState('Rebuilding the session from its record')); load(false); }, 'The replay could not be built')] }));
    }
  });
  load(true);

  function render(R) {
    clear(wrap);
    const cfg = R.config || {};
    const rep = R.report || {};
    const ts = cfg.tick_size || 0.01;
    const dec = Math.max(0, Math.round(-Math.log10(ts)));
    const px = (ticks) => F.num(ticks * ts, dec);
    const T = (rep.mid && rep.mid.t) || [];
    const N = T.length;
    const mid = (rep.mid && rep.mid.value) || [];
    const fv = (rep.fair_value && rep.fair_value.value) || [];
    const acct = rep.account_path || {};
    const posP = acct.position || [], pnlP = acct.pnl || [], botP = Array.isArray(acct.bot_pnl) ? acct.bot_pnl : null;
    const D = R.depth || {};
    const fills = rep.fills_list || [];
    const actions = (R.actions && R.actions.recorded) || 0;
    const scen = SCEN_NAME[cfg.scenario] || cfg.scenario || 'Arena';
    ctx.setTitle(`Replay: ${scen} market`);

    const meta = [badge('Simulated market', 'badge-synth'), badge(`${scen} market`)];
    if (cfg.seed !== undefined) meta.push(badge(`Seed ${cfg.seed}`));
    if (cfg.player) meta.push(badge(cfg.player));
    if (cfg.forked_from) meta.push(badge(`Taken over at ${F.clock(cfg.forked_at)}`));
    const playAgain = () => {
      prefs.set('qmd.arena.next', { scenario: cfg.scenario || 'normal', duration_s: cfg.duration_s, bot: cfg.bot !== false, seed: cfg.seed });
      ctx.navigate('#/arena');
    };
    const remove = async () => {
      const ok = await confirmDialog({ title: 'Delete this recording?', message: 'The replay will no longer be available. Leaderboard results are kept.', confirmLabel: 'Delete', danger: true });
      if (!ok) return;
      try {
        await del(`/api/arena/history/${encodeURIComponent(id)}`);
        toast('Recording deleted', 'good');
        ctx.navigate('#/arena');
      } catch (e) { toast(errorMessage(e), 'bad'); }
    };
    const played = R.ended_at ? ` Played ${F.dateTime(R.ended_at)}.` : '';
    wrap.appendChild(pageHead({
      title: `Replay: ${scen} market`,
      sub: `Rebuilt from ${F.plural(actions, 'recorded action')}: the same seed and the same orders at the same moments, so the market and your fills come out exactly as they did.${played}`,
      meta,
      actions: [button('Play this market', { kind: 'primary', iconName: 'play', onClick: playAgain, title: 'A new session with the same seed' }),
        button('Delete', { kind: 'ghost', onClick: remove }),
        h('a', { class: 'btn btn-ghost', href: '#/arena', text: 'Lobby' })],
    }));

    wrap.appendChild(R.verified
      ? callout('good', 'Identical to the recording', h('p', { text: `Every fill, both accounts and the clock match what was recorded when the session ended (fingerprint ${R.digest}). Rebuilt in ${F.num(R.compute_ms, 0)} ms.` }))
      : callout('warn', 'This replay differs from the recording', h('p', { text: `The session was recorded with QMarket Desk ${R.recorded_with || 'of another version'}, and the market of this version (${R.replayed_with}) behaves differently. What you see is what the same orders would do now; the recorded result was ${F.signedMoney(rep.pnl)}.` })));

    const mk = rep.markouts || {};
    const bot = rep.bot;
    wrap.appendChild(h('div', { class: 'stats mt-16' },
      stat({ label: 'Profit and loss', value: F.signedMoney(rep.pnl), tone: rep.pnl > 0 ? 'good' : rep.pnl < 0 ? 'bad' : null, sub: `${END_TEXT[R.end && R.end.reason] || 'Ended'} at ${F.clock(R.end ? R.end.t : 0)}` }),
      stat({ label: 'Fills', value: F.int(rep.fills), sub: `${F.int(rep.volume)} lots, ${F.pct(rep.maker_share, 0)} as maker` }),
      stat({ label: 'Markout after 5 s', value: `${F.signedNum(mk['5'], 2)} ticks`, means: 'Average move of the mid in your favour five seconds after a fill. Negative means informed traders picked you off.' }),
      stat({ label: 'Largest position', value: `${F.int(rep.max_abs_position)} lots` }),
      bot ? stat({ label: 'Market-making bot', value: F.signedMoney(bot.pnl), sub: `${F.plural(bot.fills, 'fill')} in the same market` }) : null));

    if (!N) { wrap.appendChild(card({ body: [emptyState({ title: 'Nothing to replay', message: 'The session ended before its clock ran.' })] })); return; }

    /* ---- controls ---- */
    let cur = 0;          // sample index shown
    let playing = false;
    let speed = Number(prefs.get('qmd.replay.speed', 4)) || 4;
    let pos = 0;          // seconds, fractional while playing
    const playBtn = button('Play', { kind: 'primary', iconName: 'play', cls: 'replay-play', onClick: () => (playing ? stop() : start()) });
    const speedSeg = segmented({ label: 'Replay speed', hideLabel: true, small: true, value: SPEEDS.includes(speed) ? speed : 4,
      options: SPEEDS.map((v) => ({ value: v, label: `${v}×` })), onChange: (v) => { speed = Number(v); prefs.set('qmd.replay.speed', speed); } });
    const scrub = h('input', { type: 'range', class: 'replay-scrub', min: 0, max: N - 1, step: 1, value: 0, 'aria-label': 'Session time' });
    const timeEl = h('span', { class: 'replay-time', 'aria-hidden': 'true' });
    scrub.addEventListener('input', () => { stop(); pos = Number(scrub.value); show(Number(scrub.value), true); });

    // Taking over: a new live session rebuilt from this record up to the chosen second.
    const endT = R.end ? R.end.t : T[N - 1];
    const canFork = (t) => typeof t === 'number' && t < endT && t <= (cfg.duration_s || 0) - 1;
    const takeLabel = h('span', { text: 'Take over here' });
    const takeBtn = button('', { cls: 'replay-take', iconName: 'flag', onClick: () => takeOver() });
    takeBtn.appendChild(takeLabel);
    async function takeOver() {
      stop();
      const t = T[cur];
      if (!canFork(t)) return;
      const arena = prefs.get('qmd.arena', {}) || {};
      const body = { from: { session: id, t }, speed: Number(arena.speed) || 1 };
      const name = prefs.get('qmd.player', '') || cfg.player;
      if (name) body.player = name;
      takeBtn.disabled = true;
      try {
        const r = await post('/api/arena/sessions', body);
        ctx.navigate(`#/arena/${encodeURIComponent(r.id)}`);
      } catch (e) {
        takeBtn.disabled = false;
        toast(errorMessage(e), 'bad');
      }
    }

    /* ---- charts ---- */
    const priceHost = h('div'), acctHost = h('div');
    const fillPts = (side) => fills.filter((f) => f.side === side).map((f) => ({
      x: f.t, y: f.price * ts,
      tip: [`${side === 'buy' ? 'Bought' : 'Sold'} ${F.plural(f.qty, 'lot')} at ${px(f.price)}`, `${f.liquidity === 'maker' ? 'Maker' : 'Taker'}, ${F.clock(f.t)}`,
        typeof f.markout_5s === 'number' ? `5 s later: ${F.signedNum(f.markout_5s, 2)} ticks` : 'Session ended within 5 s'],
    }));
    const priceChart = lineChart(priceHost, {
      xType: 'number', height: 300, xFormat: (v) => F.clock(v), tipX: (v) => `Time ${F.clock(v)}`, yFormat: (v) => F.num(v, dec),
      series: [
        { name: 'Mid', x: T, y: mid.map((v) => v * ts), cls: 'c-s1', fmt: (v) => F.num(v, dec + 1) },
        { name: 'Fair value (hidden while trading)', x: T, y: fv.map((v) => v * ts), cls: 'c-s2', dash: true, fmt: (v) => F.num(v, dec + 1) },
      ],
      points: [
        { name: 'Your buys', cls: 'c-own', shape: 'up', r: 6, data: fillPts('buy') },
        { name: 'Your sells', cls: 'c-own', shape: 'down', r: 6, data: fillPts('sell') },
      ],
      legend: true, xLabel: 'Market time', ariaLabel: 'Mid price and hidden fair value over the session, with your fills',
    });
    const acctSeries = [{ name: 'You', x: T, y: pnlP, cls: 'c-own', fmt: (v) => F.signedMoney(v) }];
    if (botP) acctSeries.push({ name: 'Bot', x: T, y: botP, cls: 'c-other', fmt: (v) => F.signedMoney(v) });
    const acctChart = lineChart(acctHost, {
      xType: 'number', height: 200, xFormat: (v) => F.clock(v), tipX: (v) => `Time ${F.clock(v)}`, yFormat: (v) => F.money(v, 0),
      series: acctSeries, zeroLine: true, legend: botP !== null, xLabel: 'Market time',
      ariaLabel: botP ? 'Profit and loss of you and the bot over the session' : 'Your profit and loss over the session',
    });

    // A time cursor laid over each chart's plot, placed from the chart's own scale:
    // moving it costs nothing, where redrawing the charts would not.
    const cursors = [priceChart, acctChart].map((c) => {
      const plot = c.el.children[1];
      const line = h('div', { class: 'replay-cursor', 'aria-hidden': 'true' });
      plot.appendChild(line);
      return () => {
        const g = c.geometry && c.geometry();
        if (!g || !N) { line.hidden = true; return; }
        line.hidden = false;
        line.style.left = `${Math.round(g.sx(T[cur]))}px`;
        line.style.top = `${g.mt}px`;
        line.style.height = `${g.ph}px`;
      };
    });
    const placeCursors = () => { for (const f of cursors) f(); };
    const ro = new ResizeObserver(() => requestAnimationFrame(placeCursors));
    ro.observe(priceHost);
    cleanup = () => ro.disconnect();

    /* ---- ladder at the cursor ---- */
    const mkRow = (side, i) => {
      const qtyCell = h('div', { class: 'lv-cell' }, h('span', { class: 'depth' }), h('span', { class: 'qty' }));
      const pxCell = h('div', { class: 'lv-cell' }, h('span', { class: 'px' }));
      const tagCell = h('div', { class: 'lv-cell left' });
      const tr = h('tr', { class: ['lv', side, 'static'] }, h('td', null, tagCell), h('td', null, pxCell), h('td', null, qtyCell));
      return { tr, qty: qtyCell.querySelector('.qty'), depth: qtyCell.querySelector('.depth'), px: pxCell.querySelector('.px'), tag: tagCell, i };
    };
    const rows = { asks: [], bids: [] };
    const body = h('tbody');
    for (let i = 4; i >= 0; i--) { rows.asks[i] = mkRow('ask', i); body.appendChild(rows.asks[i].tr); }
    const spreadCell = h('td', { colSpan: 3, text: '' });
    body.appendChild(h('tr', { class: 'spread-row' }, spreadCell));
    for (let i = 0; i < 5; i++) { rows.bids[i] = mkRow('bid', i); body.appendChild(rows.bids[i].tr); }
    const ladder = h('table', { class: 'ladder' },
      h('caption', { class: 'visually-hidden', text: 'Order book at the selected time: asks above, bids below, with your resting orders.' }),
      h('colgroup', null, h('col', { style: { width: '34%' } }), h('col', { style: { width: '33%' } }), h('col', { style: { width: '33%' } })),
      h('thead', null, h('tr', null, h('th', { scope: 'col', text: 'You' }), h('th', { scope: 'col', text: 'Price' }), h('th', { scope: 'col', text: 'Lots' }))), body);
    const rd = {};
    const readout = (key, label) => { rd[key] = h('dd', { text: '' }); return [h('dt', { text: label }), rd[key]]; };
    const readouts = h('dl', { class: 'replay-readouts' }, ...readout('pos', 'Position'), ...readout('pnl', 'Your profit'),
      ...(botP ? readout('bot', 'Bot profit') : []), ...readout('fv', 'Fair value'));
    const live = h('p', { class: 'visually-hidden', 'aria-live': 'polite' });

    const paint = (rws, lv, side, mine) => {
      const maxQ = Math.max(1, ...((D.bids && D.bids[cur]) || []).map((x) => x[1]), ...((D.asks && D.asks[cur]) || []).map((x) => x[1]));
      for (let i = 0; i < 5; i++) {
        const r = rws[i], L = lv[i];
        if (!L) { r.px.textContent = ''; r.qty.textContent = ''; r.depth.style.width = '0'; clear(r.tag); continue; }
        const [p, q] = L;
        r.px.textContent = px(p);
        r.qty.textContent = F.int(q);
        r.depth.style.width = `${Math.round((q / maxQ) * 100)}%`;
        const m = mine.get(`${side === 'ask' ? 'sell' : 'buy'}:${p}`);
        replace(r.tag, m ? h('span', { class: 'mine', title: 'Your resting quantity', text: `You ${F.int(m)}` }) : null);
      }
    };

    function show(i, announce) {
      cur = Math.max(0, Math.min(N - 1, i));
      if (String(scrub.value) !== String(cur)) scrub.value = String(cur);
      const t = T[cur];
      timeEl.textContent = `${F.clock(t)} / ${F.clock(T[N - 1])}`;
      takeLabel.textContent = `Take over at ${F.clock(t)}`;
      takeBtn.disabled = !canFork(t);
      takeBtn.title = canFork(t) ? 'Start a live session from this second: same market, your position and orders as they were' : 'The session ended here; pick an earlier moment';
      scrub.setAttribute('aria-valuetext', `${F.clock(t)} of ${F.clock(T[N - 1])}`);
      const bids = (D.bids && D.bids[cur]) || [], asks = (D.asks && D.asks[cur]) || [];
      const mine = new Map();
      for (const [side, p, q] of (D.own && D.own[cur]) || []) mine.set(`${side}:${p}`, (mine.get(`${side}:${p}`) || 0) + q);
      paint(rows.asks, asks, 'ask', mine);
      paint(rows.bids, bids, 'bid', mine);
      spreadCell.textContent = bids[0] && asks[0]
        ? `Spread ${F.plural(asks[0][0] - bids[0][0], 'tick')} · mid ${F.num(((asks[0][0] + bids[0][0]) / 2) * ts, dec + 1)}`
        : 'One-sided book';
      const p = posP[cur] ?? 0;
      rd.pos.textContent = p ? `${p > 0 ? 'Long' : 'Short'} ${F.plural(Math.abs(p), 'lot')}` : 'Flat';
      rd.pnl.textContent = F.signedMoney(pnlP[cur] ?? 0);
      rd.pnl.className = (pnlP[cur] ?? 0) < 0 ? 'neg' : (pnlP[cur] ?? 0) > 0 ? 'pos' : '';
      if (rd.bot) rd.bot.textContent = F.signedMoney(botP[cur] ?? 0);
      rd.fv.textContent = typeof fv[cur] === 'number' ? F.num(fv[cur] * ts, dec + 1) : F.NA;
      placeCursors();
      if (announce) live.textContent = `${F.clock(t)}: ${rd.pos.textContent}, profit ${rd.pnl.textContent}`;
    }

    function frame(prev) {
      raf = requestAnimationFrame((now) => {
        if (!playing || destroyed) return;
        pos += ((now - prev) / 1000) * speed;
        const i = Math.floor(pos);
        if (i >= N - 1) { show(N - 1, true); stop(); return; }
        if (i !== cur) show(i, false);
        frame(now);
      });
    }
    function start() {
      if (cur >= N - 1) { pos = 0; show(0, false); }
      playing = true;
      pos = Math.max(pos, cur);
      replace(playBtn, icon('pause'), h('span', { text: 'Pause' }));
      frame(performance.now());
    }
    function stop() {
      if (!playing) return;
      playing = false;
      cancelAnimationFrame(raf);
      replace(playBtn, icon('play'), h('span', { text: 'Play' }));
      show(cur, true);
    }

    const controls = h('div', { class: 'replay-controls' }, playBtn, speedSeg.el, scrub, timeEl, takeBtn);
    wrap.appendChild(card({
      title: 'Session replay', sub: 'Drag the slider or press Play. The book on the right is the market at that second, with your resting orders. Take over to trade on from any second, against the same market.', cls: 'mt-16',
      body: [controls, h('div', { class: 'arena-main mt-12' },
        h('div', null, priceHost, h('h3', { class: 'field-label mt-16', text: 'Profit and loss' }), acctHost),
        h('section', { class: 'replay-book', 'aria-label': 'Order book at the selected time' }, ladder, readouts, live))],
    }));
    show(0, false);

    /* ---- fills and insights ---- */
    const lower = [];
    if (fills.length) {
      lower.push(card({
        title: 'Your fills', sub: 'Select a fill to jump to it. The markout is how far the mid moved in your favour over the next five seconds.',
        body: [h('div', { class: 'replay-fills' }, table([
          { key: 't', label: 'Time', num: true, format: F.clock },
          { key: 'side', label: 'Side', render: (f) => h('span', { class: `tag ${f.side === 'buy' ? 'tag-buy' : 'tag-sell'}`, text: f.side === 'buy' ? 'Buy' : 'Sell' }) },
          { key: 'price', label: 'Price', num: true, render: (f) => px(f.price) },
          { key: 'qty', label: 'Lots', num: true, format: F.int },
          { key: 'liquidity', label: 'Liquidity', format: (v) => (v === 'maker' ? 'Maker' : 'Taker') },
          { key: 'markout_5s', label: '5 s markout', num: true, render: (f) => (typeof f.markout_5s === 'number'
            ? h('span', { class: f.markout_5s < 0 ? 'neg' : f.markout_5s > 0 ? 'pos' : null, text: `${F.signedNum(f.markout_5s, 2)} ticks` })
            : h('span', { class: 'muted', text: 'Ended first' })) },
        ], fills, {
          compact: true,
          rowLabel: (f) => `Jump to the ${f.side} of ${F.plural(f.qty, 'lot')} at ${F.clock(f.t)}`,
          onRowClick: (f) => { stop(); const i = Math.max(0, T.findIndex((x) => x >= f.t) - 1); pos = i; show(i, true); scrub.focus({ preventScroll: true }); controls.scrollIntoView({ behavior: 'smooth', block: 'nearest' }); },
        }))],
      }));
    }
    const ins = rep.insights || [];
    lower.push(card({ title: 'What to try next', body: ins.length ? [h('ul', { class: 'insights' }, ins.map((t) => h('li', null, icon('info'), h('span', { text: t }))))] : [h('p', { class: 'muted', text: 'No specific feedback for this session.' })] }));
    wrap.appendChild(h('div', { class: 'grid cols-2 mt-16' }, ...lower));
  }

  return {
    destroy() {
      destroyed = true;
      cancelAnimationFrame(raf);
      if (cleanup) cleanup();
    },
  };
}
