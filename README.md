# QMarket

**A C++20 research platform for market microstructure, high-frequency market making, derivatives
pricing, statistical arbitrage and portfolio risk, with a local investing application built on
it.**

QMarket has six layers:

* **Exchange.** An exact L3 matching engine sits inside an agent-based exchange simulator. Order
  flow is driven by a multivariate Hawkes process, and informed traders arbitrage a latent
  efficient price.
* **Backtester.** It is event-driven and latency-aware. Strategies trade in the same order book
  as the simulated flow, so queue position, partial fills, market impact and adverse selection
  are produced by the matching engine rather than assumed.
* **Pricing.** Derivatives pricing and volatility-surface models.
* **Econometrics.** Time-series econometrics and statistical arbitrage.
* **Risk.** Portfolio risk.
* **Application.** QMarket Desk (§2) is a local application built on the other five. One
  executable serves a browser interface on the user's machine for:
  * performance accounting from a transaction ledger;
  * portfolio risk and market regimes;
  * allocation and goal planning;
  * options and pairs trading;
  * rule backtests with overfitting statistics;
  * trade execution;
  * a live market-making arena with exact replays.

The rules:

* **Built from the source paper.** Each model comes from the paper that introduced it.
* **Validated.** Each model is checked against the paper's published numbers, an independent
  numerical method, or a reference library on identical data: statsmodels, arch, scikit-learn or
  SciPy.
* **Pinned in tests.** The reference values are fixed in the test suite.

The project has no third-party dependencies. It is about 47,600 lines of C++20 and 8,700 lines
of browser code, with 314 test cases running about 1.21 million checks. GCC, Clang and
AddressSanitizer/UBSan builds all compile with zero warnings under
`-Wall -Wextra -Wpedantic -Wshadow`.

The central study is market making under adverse selection.

* **Closed-form models lose.** Avellaneda–Stoikov and Guéant–Lehalle–Fernandez-Tapia assume
  fills come from uninformed traders. Quoting around the mid on that assumption loses money in a
  market with informed flow.
* **Forecast-aware quotes win.** Centring the same quotes on a 5-second linear forecast built
  from book and flow signals changes the result. Over 8 independent out-of-sample sessions it
  earns +\$8,919 ± 1,375 per hour, compared with −\$13,078 ± 510 for the same model quoted around
  the mid.
* **Adverse selection reverses.** The 30-second post-fill markout goes from −1.21 to +1.12 ticks
  per lot.

---

## Contents

1. [Architecture](#1-architecture)
2. [QMarket Desk](#2-qmarket-desk)
   * [2.1 Running it](#21-running-it)
   * [2.2 Tools](#22-tools)
   * [2.3 Research inside the application: which leg is the regressor?](#23-research-inside-the-application-which-leg-is-the-regressor)
   * [2.4 The Arena opponent](#24-the-arena-opponent)
   * [2.5 Research inside the application: how much of a backtest is luck?](#25-research-inside-the-application-how-much-of-a-backtest-is-luck)
   * [2.6 Research inside the application: how many regimes?](#26-research-inside-the-application-how-many-regimes)
   * [2.7 Measuring an investor's own returns](#27-measuring-an-investors-own-returns)
   * [2.8 Backups](#28-backups)
   * [2.9 Architecture and security](#29-architecture-and-security)
3. [Research results](#3-research-results)
   * [3.1 Market making under adverse selection](#31-market-making-under-adverse-selection)
   * [3.2 Empirical properties of the simulated market](#32-empirical-properties-of-the-simulated-market)
   * [3.3 Optimal execution](#33-optimal-execution)
   * [3.4 Derivatives pricing and volatility](#34-derivatives-pricing-and-volatility)
   * [3.5 Statistical arbitrage](#35-statistical-arbitrage)
   * [3.6 Portfolio construction and risk](#36-portfolio-construction-and-risk)
4. [Methods](#4-methods)
5. [Validation](#5-validation)
6. [Performance](#6-performance)
7. [Reproducing the results](#7-reproducing-the-results)
8. [Testing and continuous integration](#8-testing-and-continuous-integration)
9. [Repository layout](#9-repository-layout)
10. [Limitations and extensions](#10-limitations-and-extensions)
11. [References](#11-references)

---

## 1. Architecture

```
                         +--------------------- MarketSimulator ----------------------+
                         |  4-d Hawkes liquidity flow {MB, MS, LB, LS}                 |
                         |  Pareto placement depth, per-order exponential cancellation |
                         |  latent efficient price F_t (Brownian) -> informed IOC flow |
                         +------------------------------+------------------------------+
                                                        | OrderRequest / cancel
                                                        v
   +------------------------------------------------ OrderBook (L3) -------------------------------+
   |  dense price ladder, intrusive FIFO queues, 3-level hierarchical bitset, open-addressing map  |
   |  price-time priority; Limit / Market / IOC / FOK / PostOnly; self-trade prevention            |
   +--------+--------------------------------------------------------------------^----------------+
            | trades, cancels                                                    | strategy orders
            v                                                                    | (+ order latency)
   +------------------------------------------------ Backtester -----------------------------------+
   |  conflated L2 feed (+ feed latency), execution reports, strategy-side order state, risk check |
   |  maker rebate / taker fee, PnL and inventory sampling, markouts, spread capture               |
   +--------+-------------------------------------------------------------------------------------+
            | DepthSnapshot, trade tape, ExecReport
            v
   +------------------------------------------------ Strategy -------------------------------------+
   |  Naive | Avellaneda-Stoikov | GLFT x {mid, size-weighted mid, Stoikov micro-price, alpha}      |
   |  online calibration of Lambda(delta) = A exp(-k delta) and sigma from the tape                 |
   +-----------------------------------------------------------------------------------------------+

   pricing/ vol/    Black-Scholes, Heston, MC/RQMC, American, SABR, rough Bergomi, SVI/SSVI, Dupire
   stats/ statarb/  OLS/HAC, unit roots, cointegration, GARCH, Kalman, pairs, PCA stat-arb, PSR/DSR
   risk/            shrinkage, random-matrix denoising, min-variance, ERC, HRP, VaR/ES and backtests
   math/ core/      linear algebra, optimisers, special functions, Sobol', RNG, lock-free primitives
   net/ app/        HTTP/1.1 + WebSocket server, JSON services and the QMarket Desk application (§2)
```

| Module | Namespace | Lines | Contents |
|---|---|---|---|
| `core` | `qm` | 571 | Integer price/quantity types, xoshiro256** RNG with jump-ahead, object pool, SPSC ring, latency histogram, SHA-256 |
| `math` | `qm::math` | 2,049 | Special functions, dense linear algebra, Brent / Newton / golden-section / Nelder–Mead / Levenberg–Marquardt, Sobol′ (1,024 dimensions) |
| `lob` | `qm::lob` | 651 | L3 order book, hierarchical bitset, flat id map, depth snapshots |
| `sim` | `qm::sim` | 753 | Multivariate Hawkes simulation, likelihood, EM and goodness of fit; agent-based market |
| `signals` | `qm::signals` | 515 | Micro-price, order-flow imbalance, VPIN, realised measures, alpha features |
| `strategy` | `qm::strategy` | 540 | Avellaneda–Stoikov, GLFT, fill-intensity estimation, market makers, Almgren–Chriss |
| `backtest` | `qm::backtest` | 501 | Event-driven, latency-aware backtester |
| `pricing` | `qm::pricing` | 1,462 | Black–Scholes/Bachelier, Heston, Monte Carlo and RQMC, American options, SABR, rough Bergomi |
| `vol` | `qm::vol` | 331 | SVI, SSVI, arbitrage diagnostics, Dupire local volatility |
| `stats` | `qm::stats` | 2,947 | Descriptive statistics, OLS/HAC, ADF, cointegration, mean reversion, GARCH, Kalman, performance statistics, Gaussian hidden Markov models, CSCV backtest overfitting |
| `statarb` | `qm::statarb` | 898 | Synthetic markets, vectorised backtester, Kalman pairs, Avellaneda–Lee, five causal trading rules |
| `risk` | `qm::risk` | 745 | Covariance estimation, portfolio construction, VaR/ES and backtests |
| `net` | `qm::net` | 4,863 | HTTP/1.1 and WebSocket server, JSON, router, SHA-1, base64, embedded assets |
| `app` | `qm::app` | 15,090 | QMarket Desk: workspace, CSV import, demo data, analytics services, regimes, strategy lab, ledger and performance, backups, arena and its replays |
| tests / apps / bench | | 13,343 / 1,886 / 441 | 314 test cases, 6 research applications and `qmarket_desk`, 3 benchmark suites |
| `web/` | | 8,702 | The Desk interface: ES modules, CSS and HTML, embedded at build time |

---

## 2. QMarket Desk

QMarket Desk puts the library to work in a local application for individual investors and
students of markets. One executable, `qmarket_desk`, contains:

* a multithreaded HTTP/1.1 and WebSocket server;
* a JSON API over the library ([docs/DESK_API.md](docs/DESK_API.md));
* the browser interface, compiled into the binary.

It needs no network connection, account, database or language runtime, and it loads no
third-party code. Datasets and portfolios are files in a workspace folder on the user's own
machine. Each result comes with a reading in plain language, and the models behind it are
the ones studied in §3 and validated in §5. The product requirements are in
[docs/DESK_PRD.md](docs/DESK_PRD.md).

![QMarket Desk: overview of a portfolio](docs/images/desk-overview.png)

### 2.1 Running it

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
```
```bash
cmake --build build --target qmarket_desk
```
```bash
./build/qmarket_desk --open
```

The interface is then at `http://127.0.0.1:8740/`. On first start the workspace is created
with a demo universe and a demo portfolio, so every page has data immediately.

| Option | Default | Effect |
|---|---|---|
| `--host ADDR` | `127.0.0.1` | Interface to bind. A non-loopback address prints a warning. |
| `--port N` | `8740` | Port; `0` picks a free one. Without `--port`, a busy 8740 moves the Desk to a free port. |
| `--data-dir DIR` | `$QMARKET_HOME`, else `~/.qmarket` | Workspace folder. |
| `--web-root DIR` | embedded copy | Serve the interface from disk, for development. |
| `--threads N` | cores, at least 2 | Request worker threads. |
| `--open` | off | Open the interface in the default browser, or the one already running. |
| `--verbose` | off | Log every request. |
| `--check` | | Self-test, described below. |
| `--backup FILE` | | Write a backup of the workspace to FILE and exit; safe while the Desk runs (§2.8). |
| `--restore FILE` | | Check FILE, stage it, and restore it before starting (§2.8). |

Launching the Desk again while it runs is safe. Before binding, it calls `/api/health` on its
port.
* If the answer comes from a QMarket Desk on the same workspace (it reports
  `"app": "qmarket-desk"` and its folder), the new launch opens that instance when given
  `--open`, and exits 0.
* If the port belongs to another program, or to a Desk on another workspace, the new launch
  binds a free port instead, unless `--port` was given. In that case it stops with an error
  naming the owner.

A bind that loses a race for the port falls back in the same way. A Desk also holds an advisory
`flock` on `<workspace>/.desk.lock` for as long as it runs, so a second Desk on another port
cannot open the same workspace. It stops with a message naming the process that holds it, and
the kernel releases the lock if the holder dies. Ctrl+C, `SIGTERM` and
`SIGHUP` (closing the terminal) stop the server cleanly, unless hangups were already ignored
(`nohup`).

**Installing.** `cmake --install build` installs:
* `qmarket_desk`, with the interface embedded;
* a desktop entry (`qmarket-desk.desktop`, which runs `qmarket_desk --open` in a terminal);
* a scalable icon;
* the documentation.

From the build directory, `cpack -G TGZ` and `cpack -G DEB` build a tarball and a Debian
package. The package's dependencies are read from the binary by `dpkg-shlibdeps`: libc6,
libgcc-s1 and libstdc++6. The stripped executable is about 2.3 MB. CI builds both packages on
every push and keeps them as workflow artifacts.

`--check` starts the server on a free port with a temporary workspace and calls every
service over loopback HTTP. It checks the shape of each response, that a downloaded backup
passes the restore checks, and that the embedded interface is served, then exits non-zero on
any failure. CI runs it on every push:

```
QMarket Desk 0.1.0 self-test on http://127.0.0.1:41391/
  ok   health           /api/health                   0.4 ms
  ok   datasets         /api/datasets                 0.2 ms
  ok   dataset detail   /api/datasets/demo            3.5 ms
  ok   portfolios       /api/portfolios               0.5 ms
  ok   risk             /api/risk                   218.2 ms
  ok   optimise         /api/optimize                13.7 ms
  ok   plan             /api/plan                    19.3 ms
  ok   option price     /api/options/price           10.9 ms
  ok   option strategy  /api/options/strategy         7.5 ms
  ok   pairs scan       /api/pairs/scan              66.0 ms
  ok   performance      /api/performance              1.5 ms
  ok   regimes          /api/regimes                 28.2 ms
  ok   strategy lab     /api/lab/run                 51.1 ms
  ok   execution        /api/execution/plan           0.4 ms
  ok   arena            /api/arena/sessions          16.9 ms
  ok   leaderboard      /api/arena/leaderboard        0.2 ms
  ok   arena history    /api/arena/history            0.2 ms
  ok   backup           /api/backup                   0.3 ms
  ok   interface        /                        embedded
PASSED: 0 of 19 checks failed
```

### 2.2 Tools

| Tool | What it answers | Methods |
|---|---|---|
| Data and portfolios | Bring in prices; record holdings; keep a copy | CSV import in wide, long or OHLCV layout, with the layout, separator and date format detected per file. Dates are inner-joined across symbols, and suspicious moves produce warnings. Portfolios are kept as shares plus cash, as weights, or as a transaction ledger. The whole workspace can be backed up to one checked tar file and restored from it (§2.8). |
| Performance | What have the holdings earned, what has the investor's own money earned, and what gains have the sales realised? | A dated ledger of deposits, withdrawals, buys, sells, dividends and fees, replayed into holdings and cash. Time-weighted return chains daily returns; money-weighted return is an XIRR (Brent's method); months and years use Modified Dietz. A benchmark account receives the same flows. Realised and unrealised gains are computed by tax lot under FIFO, LIFO, highest cost first and average cost, split into short and long term. A rebalancer works to tolerance bands with minimum trades, whole shares, costs and lot-aware sells (§2.7). |
| Portfolio risk | How much could this portfolio lose, and which model should be trusted? | VaR and expected shortfall from historical simulation, Gaussian, Cornish–Fisher, and filtered historical simulation on GARCH(1,1) and GJR-GARCH(1,1). Each model is backtested over a rolling 500-day window with the Kupiec and Christoffersen tests; the recommended model is the cheapest one that passes. Also: sample, Ledoit–Wolf, constant-correlation Ledoit–Wolf or random-matrix-denoised covariance; Euler risk contributions; drawdown, rolling volatility, the worst days and months; user-defined shock scenarios; a next-day GARCH volatility forecast with its half-life. |
| Market regimes | Is the market calm or turbulent now, and how long do such spells last? | A Gaussian hidden Markov model of daily returns, with 1 to 3 states fitted by Baum–Welch EM from several starts. The number of states is chosen by BIC among models whose states persist. The output gives each regime's volatility, expected duration and VaR, the current regime from filtered probabilities only, tomorrow's regime mix and its 99% VaR, and the Viterbi path (§2.6). |
| Optimiser | What allocation, and what trades get there? | Equal weight, inverse volatility, minimum variance (unconstrained and long-only), equal risk contribution, hierarchical risk parity and maximum diversification, with a weight cap. Each method gets a walk-forward backtest after costs, a probabilistic Sharpe ratio, effective number of assets, and the trade list from current holdings. |
| Goal planner | Will the savings plan reach the target, and how much can be withdrawn? | Monte Carlo with up to 50,000 paths. Monthly returns come from a stationary block bootstrap of the portfolio's own history, or from a Student-t model. The plan covers contribution growth, inflation, monthly fees and inflation-indexed withdrawals. Outputs are fan charts in nominal and real terms, the probabilities of reaching the target and of running out, and the fee drag. The withdrawal that survives 90% of paths is exact rather than searched: before depletion, wealth on each path is affine in the withdrawal. |
| Options lab | What is this option or spread worth, and what can it make or lose? | Black–Scholes and Heston (COS) for European options; American options on a 1,001-step Leisen–Reimer tree, with the early-exercise premium shown. Greeks through vanna and volga, and implied volatility by Brent's method. Multi-leg strategies get payoff at expiry and at a chosen date, breakevens, position Greeks, and chance of profit from 200,000 lognormal or Student-t terminal prices. Smiles are fitted with SVI, with Durrleman's butterfly condition and the implied risk-neutral density. |
| Pairs scanner | Which pairs really mean-revert, and would trading one have paid? | Engle–Granger tests on every pair, with MacKinnon p-values, a Bonferroni threshold, the expected number of false positives, half-life and Hurst exponent. Then a walk-forward backtest with the latent-spread Kalman model on log prices (§2.3), a stationary-bootstrap Sharpe interval and the deflated Sharpe ratio for the number of pairs scanned. |
| Strategy lab | Does this trading rule work, or is its best setting only the luckiest? | Five causal rules from the literature (time-series and cross-sectional momentum, moving-average crossover, short-term reversal, volatility targeting), backtested after costs over a grid of up to 200 settings in one common window. Each run reports the probability of backtest overfitting by combinatorially symmetric cross-validation (12,870 splits at 16 blocks), the deflated Sharpe ratio of the best setting, a Sharpe heat map over two parameters, and equal-weight buy and hold (§2.5). |
| Execution planner | How should a large order be worked, and what will it cost? | The Almgren–Chriss closed-form schedule, with impact parameters calibrated from spread, average daily volume and volatility. It shows expected cost and its standard deviation against TWAP, the efficient frontier over risk aversion, peak participation, and the trade's half-life 1/κ. |
| Arena | What is it like to make markets against informed flow? | The agent-based simulator of §4.4, run in real time over a WebSocket: Hawkes order flow, informed traders and optional news jumps. The player trades limit, market, IOC and post-only orders with 50 ms latency, maker rebates and taker fees, against a GLFT market-making bot (§2.4). The end-of-session report gives P&L, spread capture, markouts at 1, 5 and 30 seconds, and the fair value the player could not see; a local leaderboard keeps the best sessions. Every session can be replayed exactly and taken over from any second (§2.4). |
| Methods | What does each number mean? | A reference page for every model used: definition, assumptions and the original paper. |

A command palette (Ctrl+K, ⌘K or /) finds any page, portfolio or action by fuzzy search. Every
page has light and dark themes and works down to a 390-pixel phone screen. An axe-core audit
of every page, in both themes and at both widths, reports no WCAG 2.1 AA violations.

<p>
<img src="docs/images/desk-risk.png" width="49%" alt="Portfolio risk: model comparison and backtests">
<img src="docs/images/desk-options.png" width="49%" alt="Options lab: iron condor payoff and Greeks">
</p>
<p>
<img src="docs/images/desk-pairs.png" width="49%" alt="Pairs scanner: walk-forward backtest">
<img src="docs/images/desk-arena.png" width="49%" alt="Arena: live order book and price chart">
</p>

Each service handles a request quickly on the demo universe (4-vCPU VM, Release build; the
best of three):

| Request | Work | Time |
|---|---|---|
| Portfolio risk, 3 years | 5 models, 1,280 one-day-ahead backtest forecasts including 26 GARCH refits | 234 ms |
| Optimiser | 7 methods, each with a walk-forward backtest | 21 ms |
| Goal planner | 5,000 bootstrap paths over 30 years, with a withdrawal phase | 28 ms |
| American option | 1,001-step Leisen–Reimer tree with Greeks | 11 ms |
| Heston option | COS price with bump-and-reprice Greeks | 2 ms |
| Iron condor | 4 legs, 241-point payoff grid, 200,000 Student-t paths | 10 ms |
| Smile | SVI fit to 9 quotes, density and arbitrage check | 16 ms |
| Pairs scan | 66 Engle–Granger tests with MacKinnon p-values | 68 ms |
| Pairs backtest | two direction fits, walk-forward Kalman, bootstrap interval | 465 ms |
| Execution plan | closed form, TWAP comparison and a 12-point frontier | 1 ms |
| Performance | example ledger of 203 transactions over 7.7 years: TWR, XIRR, Modified Dietz, four lot methods | 3 ms |
| Rebalance | five targets with bands, whole shares and lot-aware sells | 1 ms |
| Market regimes | 2,519 returns, K = 1, 2, 3, eight EM starts each | 105 ms |
| Strategy lab | 25 to 54 settings, each backtested, then 12,870 CSCV splits | 43–53 ms |
| Backup / checked restore | 30 MB workspace of 200 files: archive and SHA-256 / every check | 0.43 s / 0.34 s |

### 2.3 Research inside the application: which leg is the regressor?

The demo universe has a known answer. Eleven of its twelve price series are simulated with
GARCH volatility, Student-t shocks (5 degrees of freedom), market, rates and sector factors, a
crash and a rate shock. The twelfth is built as a cointegrated partner of the first healthcare
stock:

$$\log P_{\text{HLTH-2},t} = \log P_{\text{HLTH-1},t} + \log 0.6 + b_t,\qquad b_t = 0.92\,b_{t-1} + \varepsilon_t,$$

with a basis b of 3% stationary standard deviation and a half-life of 8.3 days. So the true
relationship has a log hedge ratio of 1, φ = 0.92, and HLTH-1 is the leg that moves on its own.

**The scan.** Of the 66 pairs, 7 have an Engle–Granger p-value below 5%, against 3.3 expected
false positives if none were cointegrated. Only HLTH-1/HLTH-2 clears the Bonferroni threshold
of 0.00076 (p = 5×10⁻⁶, OLS hedge ratio 0.96, half-life 7.9 days).

**Direction matters for the latent-spread model.** The model is
`log y = α + β_t log x + s_t + ε_t`, with β a random walk and s an AR(1) spread. It conditions
on x. With HLTH-1 as y and HLTH-2 as x, the regressor itself carries the basis. The spread
conditional on that x is no longer the stationary basis, and the maximum-likelihood fit puts
φ at its 0.999 bound:

| Model | φ | Half-life | Spread s.d. | Trades | Sharpe, out of sample |
|---|---|---|---|---|---|
| HLTH-2 on HLTH-1 (correct) | 0.923 | 8.7 days | 2.97% | 26 | 1.90 |
| HLTH-1 on HLTH-2 (reversed) | 0.999 (bound) | 693 days | 16.4% | 6 | 0.13 |

Engle–Granger hides this, because OLS residuals are stationary in both directions. The
service therefore fits both orders on the calibration window only. It keeps the order with
the higher joint log-likelihood `log p(y | x) + log p(x)`, where x follows a Gaussian random
walk. On the demo, that order is HLTH-2 on HLTH-1, by 77.5 log-likelihood points, and the
result is the same whichever leg the user enters first. Filtering on log prices makes the
hedge a dollar ratio, so the position holds 1 unit of currency of y against β of x; the fitted
β ends at 1.02, against a true value of 1.

**The backtest after the choice** (entry |z| = 2, exit 0.5, stop 4, 2 bp per trade, 500-day
calibration, re-estimated every 63 days on a 750-day window):

| Pair | φ | Trades | Sharpe | 95% bootstrap interval | Deflated Sharpe (66 trials) |
|---|---|---|---|---|---|
| HLTH-2 / HLTH-1 (planted) | 0.923 | 26 | 1.90 | [1.41, 2.40] | 1.00 |
| BOND-AGG / GOLD-SPOT (2nd in scan) | 0.962 | 5 | −0.57 | [−1.25, 0.14] | 0.00 |
| HLTH-1 / UTIL-1 (3rd) | 0.999 (bound) | 6 | 0.27 | [−0.27, 0.81] | 0.05 |
| HLTH-2 / UTIL-1 (4th) | 0.964 | 9 | 0.44 | [−0.06, 0.98] | 0.13 |
| TECH-2 / REIT-1 (5th) | 0.974 | 3 | −0.37 | [−0.93, 0.24] | 0.00 |

The planted pair earns 9.0% a year at 4.6% volatility with a 4.0% maximum drawdown. Every
nominally significant false positive fails out of sample, and the deflated Sharpe ratio
separates them from the real pair.

### 2.4 The Arena opponent

The Arena's bot is the forecast-aware GLFT quoter of §3.1, scaled down to play against a
person:
* 2-lot post-only quotes;
* a fair value of mid + a 5-second linear forecast, capped at ±0.5 ticks;
* decisions at 2 Hz and the player's own 50 ms latency.

It calibrates its microprice chain and forecast once per scenario, on a separate session. It
re-fits σ and the fill intensity Λ(δ) = A·exp(−kδ) online from the tape.

Its results over 24 seeds of 300 simulated seconds, with no player:

| Scenario | Bot P&L per session | Sessions positive | Fills | Markout 1 s / 5 s / 30 s (ticks per lot) |
|---|---|---|---|---|
| Calm | +205 ± 32 | 24/24 | ~87 | −0.06 / +0.08 / +0.48 |
| Normal | +116 ± 25 | 20/24 | ~158 | −0.37 / −0.45 / −0.50 |
| Volatile | +292 ± 26 | 24/24 | ~339 | −1.00 / −1.22 / −1.20 |
| News | +75 ± 29 | 16/24 | ~163 | −0.53 / −0.74 / −0.73 |

Markouts are negative in every scenario but calm, so informed traders do pick the bot off.
On the normal scenario the 5-second loss is 0.45 ticks per lot, smaller than the 0.73 ticks of
spread captured plus the 0.2-tick maker rebate, and that margin is the bot's profit. Quoted
around the mid with the same model and no forecast, it loses −170 ± 36 per session, with 2 of
24 positive. A player who quotes symmetrically around the mid meets the result of §3.1 at first
hand.

**Replays by event sourcing.** Each session is recorded as its configuration plus the client
messages, each stamped with the session time at which the engine handled it. No prices are
stored.

The simulator is only ever stepped, never jumped, so the market depends on the seed and those
stamps and not on how the wall clock was chunked. A fresh engine advanced to each stamp
(`advance_to`) and fed the message therefore rebuilds the session. A 64-bit FNV-1a
fingerprint proves it: it covers every fill, both accounts, the clock and the end reason.

The tests compare end reports byte for byte against the live sessions:
* in all four scenarios, with and without the bot;
* with the clock advanced in random steps;
* with pauses, rejected orders, cancels and early ends.

A record costs about 90 bytes per action. Rebuilding a 300-second session with 430 actions
takes under 20 ms, and an hour with 5,100 actions under 200 ms. The replay also derives what
the live session never stored: the top five levels of the book and the player's resting orders
at every second, and each fill's 5-second markout.

The same machinery gives **take-overs**: a new live session that applies a record's journal
up to a chosen second, then hands the player a paused market from there. The book, the hidden
fair value, both accounts and the player's resting and in-flight orders are all exactly as
they were. The tests check the claim directly. They fork at the start, between messages,
exactly at a message's time and near the end, then feed the fork the rest of the original
journal: it ends with the original's fingerprint, fill for fill. Since everything before the
fork is shared, the report's comparison with the original isolates the effect of the new
decisions. Forks are never ranked, so a good moment cannot be retried until the result is
lucky.

### 2.5 Research inside the application: how much of a backtest is luck?

The strategy lab exists to answer this question for whoever uses it. Each rule comes from its
source paper:
* time-series momentum (Moskowitz, Ooi & Pedersen 2012);
* the moving-average crossover (Brock, Lakonishok & LeBaron 1992);
* cross-sectional momentum (Jegadeesh & Titman 1993);
* short-term reversal (Lehmann 1990; Lo & MacKinlay 1990);
* volatility targeting (Moreira & Muir 2017).

Each rule has an explicit warm-up, and a test checks that no rule uses a price after the day it
trades. Every setting in a grid is backtested over the same window, starting after the longest
warm-up, with costs on every change of weight. Two statistics then ask whether the best setting
is better than luck:

* **The probability of backtest overfitting** (PBO), by combinatorially symmetric
  cross-validation (Bailey, Borwein, López de Prado & Zhu 2017). The history is cut into 16
  blocks. For each of the C(16, 8) = 12,870 ways of choosing half of the blocks as the
  in-sample period, the setting with the best in-sample Sharpe ratio is ranked out of sample.
  PBO is the share of splits in which it lands at or below the median. Per-block moments are
  computed once, so each split costs O(N·S) rather than O(T·N), and a split and its complement
  share one pass. For 200 settings over 2,393 days, the 12,870 splits take about 40 ms on one
  core, and the whole run, backtests included, takes 55–76 ms on four.
* **The deflated Sharpe ratio** (Bailey & López de Prado 2014) of the best setting: the
  probability that its true Sharpe ratio is positive, measured against the expected maximum of
  N Sharpe ratios with no skill. The spread of the N observed Sharpe ratios sets that maximum.

On the demo universe (12 synthetic assets, about nine years, 5 bp costs, each rule's default
grid):

| Rule | Settings | Best Sharpe | Median Sharpe | Buy and hold | PBO | Deflated Sharpe | Slope of OOS on IS | In-sample best loses OOS |
|---|---|---|---|---|---|---|---|---|
| Time-series momentum | 32 | 0.23 | −0.07 | 0.23 | 64% | 14% | −0.94 | 72% |
| Moving-average crossover | 25 | 0.51 | 0.27 | 0.36 | 29% | 84% | −0.98 | 15% |
| Cross-sectional momentum | 32 | 0.51 | 0.13 | 0.35 | 48% | 54% | −0.69 | 41% |
| Short-term reversal | 54 | 0.74 | −0.15 | 0.45 | 18% | 1% | −0.41 | 38% |
| Volatility targeting | 30 | 0.47 | 0.45 | 0.34 | 82% | 91% | −1.00 | 17% |

**The two statistics answer different questions, and they disagree in both directions.**

* **Volatility targeting: PBO 82%, deflated Sharpe 91%.** Its 30 settings are nearly the same
  strategy: the variance of their Sharpe ratios is 0.0003. Which one wins in-sample is noise,
  so the ranking does not carry over, and PBO is high. But the deflation is mild, because no
  setting stands out, and every setting earns about the same Sharpe ratio, above buy and hold.
  The verdict is that the parameter does not matter, not that the rule is overfit.
* **Short-term reversal: PBO 18%, deflated Sharpe 1%.** Here the ranking does carry over, but
  for a mechanical reason. The daily-rebalanced settings turn their capital over up to 221
  times a year, and after 5 bp a trade their Sharpe ratios fall as low as −2.15. Slower
  settings survive the costs: across the 54 settings, the rank correlation between Sharpe ratio
  and turnover is −0.64. That systematic, cost-driven spread gives a cross-setting Sharpe
  variance of 0.42. The deflated Sharpe ratio reads all of it as luck, so its expected maximum
  under no skill is 1.49, far above the best observed 0.74. This value of 1.49 was recomputed
  independently from the response and matches to the third decimal. The formula assumes that
  trials differ only by sampling noise. When they differ systematically, as here by cost drag,
  it deflates too much. Whenever the hurdle exceeds the best result, the lab says so in a note,
  and it names costs when Sharpe ratio and turnover have a rank correlation of −0.5 or less.
* **Time-series momentum.** Both statistics agree: the best of 32 settings only matches buy and
  hold, and the in-sample winner loses money out of sample in 72% of splits.

**The degradation slope is close to −1 for every rule, and that is largely built in.** The
in-sample and out-of-sample halves partition one fixed history. A setting's full-sample mean
return therefore pins the sum of its two halves, so its out-of-sample half must be worse by as
much as its in-sample half is better. When all settings have equal full-sample quality, the
regression of out-of-sample on in-sample Sharpe across splits has a slope of −1. Only real
differences between settings pull it towards zero. Reversal's −0.41, the shallowest slope, comes
from its large cost-driven differences. The slope is better read against −1 than against the
+1 of a perfectly persistent edge.

The tests pin:
* the fast CSCV against a direct enumeration of every split;
* PBO near ½ on settings of pure noise (the mean over 20 samples) and near 0 with one planted
  edge;
* the logit's antisymmetry and its bound of ln N;
* each rule's signals and positions against hand computations.

### 2.6 Research inside the application: how many regimes?

The regime model is a Gaussian hidden Markov model of daily log returns (Hamilton 1989). It is
fitted by Baum–Welch EM with Rabiner's scaled forward–backward recursions, from eight starts:
quantile-based and seeded random. Every start gets 30 iterations, and the three best run on to
convergence (the em-EM strategy of Biernacki, Celeux & Govaert 2003). A floor on each state's
variance, 1% of the sample variance, keeps the likelihood bounded. Because the expected
complete-data log-likelihood is unimodal in each variance, the floored M-step is still the
exact maximiser, and EM still never decreases the likelihood. The model is chosen by BIC, with
K² + 2K − 1 free parameters.

BIC alone gets regimes wrong on daily returns. On the demo portfolio (30% TECH-1, 40% BOND-AGG,
30% GOLD-SPOT; 2,519 returns):

| States | Log-likelihood | Parameters | BIC | Shortest expected spell | Every state persists (a_ii ≥ ½) |
|---|---|---|---|---|---|
| 1 | 9,260.3 | 2 | −18,504.9 | | yes |
| 2 | 9,503.6 | 7 | −18,952.4 | 10.8 days | yes |
| 3 | 9,536.9 | 14 | **−18,964.2** | 1.5 days | no |

BIC prefers three states by 11.8 points. But the third model's most volatile state lasts 1.5
days on average: it is a mixture component for the fat tails of daily returns, isolated large
moves, not a regime anyone could act on. The Desk therefore lets BIC choose only among models
in which every state persists, a_ii ≥ ½, so each spell lasts at least two days on average. The
response names the model that BIC alone preferred and the reason it was set aside, and
`persistent_only: false` turns the rule off.

The chosen two-state model:

| Regime | Volatility (a year) | Mean (a year) | Expected spell | Long-run share | 99% one-day VaR |
|---|---|---|---|---|---|
| Calm | 6.8% | 5.4% | 35.8 days | 77% | 0.97% |
| Turbulent | 15.9% | 6.2% | 10.8 days | 23% | 2.28% |

Turbulent volatility is 2.3 times calm volatility. The regimes are told apart by volatility. The
means, 5.4% and 6.2% a year, are well within each other's error: the turbulent mean's
standard error over its 517 days is about 11 points a year. That is usual for daily means.

The "current regime" uses filtered probabilities only, P(state | returns up to today). A test
checks that appending future data does not change them. Tomorrow's VaR is the 99% quantile of
the two-component Gaussian mixture implied by today's filtered probabilities and the
transition matrix: 2.2% on the last day of the sample. The shaded history uses smoothed
probabilities and the Viterbi path. Both use later data, and the page labels them as a
historical reading.

The tests pin:
* recovery of a simulated two-state process;
* EM's monotone likelihood;
* the one-state model against the closed-form Gaussian MLE;
* the forward–backward probabilities and the Viterbi path against brute-force enumeration of
  every state path;
* BIC choosing two states for a two-state process and one for noise.

### 2.7 Measuring an investor's own returns

A portfolio can be kept as a dated ledger instead of a list of holdings. Replaying the ledger
in date order gives the holdings and cash on every day. A sale of more shares than are held is
refused, and so is cash below zero at a close, since the Desk models no margin. Imports from
broker CSV files are all or nothing, and each refusal names its line.

Two returns answer two different questions, and the page shows both:

* **Time-weighted return** (TWR). It chains daily returns, with flows at the start or the end
  of the day, so the size and timing of deposits and withdrawals do not move it. It measures
  the investments, and is what a fund or benchmark is compared on (GIPS). A test varies the
  size and timing of flows under uniform price moves and checks that TWR does not change.
* **Money-weighted return** (MWR). It is the XIRR of the investor's own cash flows: the single
  annual rate, on an actual/365 basis, that discounts every deposit, withdrawal and the final
  value to zero. It is found by a scan for sign changes, each refined by Brent's method (§4.11).
  It measures the investor's money, so it rewards adding money before a rise. Months and years
  use Modified Dietz (Dietz 1968), which weights each flow by the fraction of the period it
  was invested.

The example ledger runs from 2018 to 2025 with 203 transactions:
* 92 monthly deposits and 95 purchases;
* 7 dividends and 7 account fees;
* one withdrawal and one sale.

It turns 75,250 of net deposits into 89,392.

| | Holdings (TWR) | Own money (MWR) |
|---|---|---|
| Example ledger | 2.14% a year | 3.95% a year |
| Equal-weight benchmark fed the same flows | 2.54% a year | 5.88% a year |

The money-weighted return is the higher of the two because 63% of the deposits arrived after the
April 2018 peak, at lower prices. An independent Python XIRR over the same 94 cash flows gives
3.9537%, matching to the sixth decimal. The test suite pins the XIRR against the worked example
of the spreadsheet function, 37.3362535%, to 10⁻⁸.

**Tax lots.** The one sale realises a different gain under each lot method, but realised plus
unrealised gain is the same under all four, 12,955.96, because the method only moves gain
between now and later:

| Lot method | Realised (all long term) | Unrealised |
|---|---|---|
| First in, first out | −1,276.17 | +14,232.13 |
| Last in, first out | +917.35 | +12,038.61 |
| Highest cost first | −1,276.17 | +14,232.13 |
| Average cost | −40.35 | +12,996.31 |

FIFO and HIFO agree here because the earliest TECH-1 lots were also the most expensive; the
tests separate the two on hand-built ledgers. Rebalancing the example to new targets takes 5
trades and 27.9% turnover, with every weight within 1.0 point of its target. Drawing the sales
from the highest-cost lots realises an estimated gain of 539, against 2,192 under FIFO. The
lot-aware option, which picks the lots with the least gain, gives the same 539 here.

### 2.8 Backups

A backup is the whole workspace as one POSIX ustar archive, readable by any tar program. Its
first entry is a manifest with each file's size and its SHA-256, computed by the project's own
FIPS 180-4 implementation and pinned to the standard's test vectors. The services write every
file by atomic rename, so a backup taken while the Desk runs holds a complete version of each
file. The Desk writes the archive deterministically: the same workspace at the same time gives
the same bytes.

Restoring trusts nothing in the file. Before anything is written, the reader checks:
* every header checksum;
* sizes against the archive's length;
* entry types: regular files and folders only, so no links, devices, sparse files or GNU
  long-name entries;
* safe relative paths;
* no entry twice;
* the manifest against the files actually present;
* that every file parses as JSON.

A pax extended header may set the next entry's path. Its other records, such as times and
extended attributes, are ignored, and records that would change a size or a link are refused.
macOS `._` metadata files are skipped. As a one-off interoperability check, Desk backups were
unpacked and repacked in every format: by GNU tar (ustar, gnu, pax, and posix with xattrs), by
Python's `tarfile` (ustar, gnu and pax), and from inside the folder. The reader accepted every
repacked archive. A gzip, bzip2, xz, zstd or zip file is named as such rather than called
damaged.

A restore never replaces files under a running Desk. It is staged, then applied at the next
start before any service reads the workspace:
1. the checked files go to `.restore-pending/`, with a `.ready` marker written last;
2. at startup, a kept folder `.before-restore-<UTC time>` is named in a `.phase1` marker;
3. the current workspace moves into that folder;
4. `.phase2` is written, and the backup moves into place.

If the process is killed at any step, the next start resumes from that step with the same
kept folder. The tests simulate an interruption at each step. A staging folder without
`.ready` is an upload that never finished, and is discarded. The three most recent replaced
workspaces are kept. The kept-folder names always sort after existing ones, even for several
restores in one second, so that pruning removes the oldest. A test caught the first version
reusing a freed name and pruning the newest.

From the interface, the upload is base64 inside a JSON body. That keeps the rule that a
cross-site form cannot post to the Desk, at the cost of a third more bytes. Backups over about
36 MB use `qmarket_desk --restore`. A 30 MB workspace backs up in 0.43 s and is checked in
0.34 s. The checks are mostly SHA-256 at 250 MB/s in portable C++ and JSON parsing at
270 MB/s.

### 2.9 Architecture and security

```
 browser (ES modules, SVG charts)            scripts, notebooks
        |  HTTP/1.1 + WebSocket (RFC 6455)         |  HTTP + JSON
        v                                          v
 +------------------------------ qm::net::HttpServer ------------------------------+
 |  I/O thread: epoll (poll fallback) + eventfd waker, incremental HTTP parser,     |
 |  keep-alive, chunked bodies, WebSocket framing with its own SHA-1 and base64    |
 |  worker pool: handlers run off the I/O thread; completions return by queue       |
 |  checks: Host allowlist, Origin on state-changing requests, JSON content type,   |
 |  size limits, idle and close timeouts, graceful shutdown with a 3 s grace       |
 +-----------+---------------------------------------------------+-----------------+
             | Router: REST routes                                | /ws/arena/:id
             v                                                    v
 +---------- qm::app services -----------+          +--------- ArenaManager ---------+
 | risk, regimes, optimise, plan,        |          | sessions: MarketSimulator +   |
 | options, pairs, lab, execution,       |          | OrderBook + latency queue +    |
 | ledger, performance, rebalance,       |          | GLFT bot, ~10 Hz ticks,        |
 | workspace, backup                     |          | report, leaderboard, history,  |
 +-----------+---------------------------+          | replay and take-over           |
             | library calls                         +--------------------------------+
             v
   qm::risk  qm::stats  qm::pricing  qm::vol  qm::statarb  qm::strategy  qm::sim  qm::lob
```

* **Server.** One I/O thread owns every socket and runs an epoll loop, woken through an
  eventfd; other platforms fall back to poll and a pipe. The HTTP/1.1 parser is incremental and
  strict: conflicting `Content-Length` and `Transfer-Encoding` headers are a 400. It handles
  chunked bodies, pipelining and keep-alive. Limits are 64 KiB of headers, 256 connections and a
  30 s idle timeout. The body limit is 16 MiB by default, and the Desk raises it to 48 MiB for
  CSV imports and backup restores. Handlers run on a worker pool, so a slow request never
  blocks the event loop. On SIGINT or SIGTERM the server stops accepting, finishes in-flight
  requests and sends WebSocket close frames, within a 3-second grace period.
* **WebSocket.** RFC 6455 with:
  * the handshake, using the server's own SHA-1 and base64;
  * reassembly of fragmented messages;
  * rejection of unmasked client frames and of reserved bits;
  * streaming UTF-8 validation of text frames;
  * ping and pong, and a close handshake with a timeout;
  * limits of 1 MiB per message and 8 MiB of queued output.
* **Local-only by default.** The server binds to loopback. Three checks stop a web page in the
  same browser from driving it:
  * a `Host` allowlist, which defeats DNS rebinding;
  * an `Origin` check on every state-changing request and on WebSocket upgrades, against
    cross-site request forgery;
  * a required `application/json` content type, which a cross-site form cannot send.
* **Response headers.** A strict Content-Security-Policy (`default-src 'self'`,
  `frame-ancestors 'none'`), plus `nosniff`, `no-referrer` and `X-Frame-Options: DENY`.
  Static files are served with content-hash ETags; path traversal is rejected.
* **Persistence.** Every write goes to a temporary file, which is fsynced, renamed over the
  target, and followed by an fsync of the directory. A crash therefore leaves either the old
  file or the new one, never a torn file. One Desk at a time holds a workspace's advisory lock,
  and a restore replaces the workspace only at startup, in resumable phases (§2.8).
* **Interface.** About 8,700 lines of plain ES modules and CSS: no framework, no build step,
  no external requests. Charts are hand-drawn SVG, with tooltips, keyboard focus, data-table
  fallbacks, and light and dark themes. At build time, `cmake/embed_assets.cmake` turns
  `web/` into byte arrays linked into the executable.
* **Determinism.** Arena sessions are reproducible from their seed: the same seed and the same
  actions give the same report. Without player input, the market also does not depend on how
  the clock is advanced. Getting there meant fixing one bug. The simulator drew the size and
  the price of a limit order as two arguments of one function call, whose evaluation order C++
  leaves unspecified, so GCC and Clang built different markets from the same seed. The draws
  are now sequenced, and the research applications print byte-identical results under both
  compilers.

---

## 3. Research results

All numbers in this section are produced by the applications in `apps/`, with the seeds given.
Every stochastic component is seeded, so the tables reproduce exactly on any platform that uses
the same compiler and flags (see [Reproducing the results](#7-reproducing-the-results)).

### 3.1 Market making under adverse selection

**Question.** The classical optimal market-making models have closed-form quotes:

* Avellaneda & Stoikov (2008)
* Guéant, Lehalle & Fernandez-Tapia (2013), abbreviated GLFT

Both assume fills arrive as Poisson processes whose intensity depends only on quote depth, so
they assume no information in order flow. How do these quotes perform when some traders know
more than the market maker, and what fixes them?

**Setup** (`qm_market_making 1 2024`):

| Item | Value |
|---|---|
| Market | Agent-based simulator ([§4.4](#44-agent-based-market-simulator)); tick \$0.01, lot of 100 shares, so one tick-lot is \$1 |
| In-sample session | Seed 2024, 2 hours. It calibrates Λ(δ), the micro-price chain and the linear alpha |
| Out-of-sample sessions | Seed 2025 for the detailed table; seeds 2125–2132 for the 8-session robustness study |
| Latency | 250 µs order entry, 150 µs market data and execution reports |
| Quoting | 5-lot post-only quotes, inventory limit 60 lots, 60 s warm-up, 1 h of trading |
| Fees | 0.20 tick/lot maker rebate, 0.30 tick/lot taker fee |
| GLFT parameters | Risk aversion γ = 0.1; (A, k) recalibrated from the tape every 60 s; σ by EWMA |

**In-sample calibration.**

* **Fill intensity.** Λ(δ) = 12.234 · e^(−1.587 δ) per second, with δ in ticks (log-linear
  fit, R² = 0.988).
* **Micro-price.** The Stoikov chain is estimated from 25,137 transitions on 250 ms samples, and
  its series converges in 20 terms. The adjustment is antisymmetric and monotone in the queue
  imbalance I, and stays inside the half-spread:

  | I | 0.05 | 0.15 | 0.25 | 0.35 | 0.45 | 0.55 | 0.65 | 0.75 | 0.85 | 0.95 |
  |---|---|---|---|---|---|---|---|---|---|---|
  | g*(I, S = 1 tick) | −0.404 | −0.306 | −0.213 | −0.125 | −0.041 | 0.041 | 0.125 | 0.213 | 0.306 | 0.404 |
  | first-order g₁ | −0.419 | −0.321 | −0.223 | −0.130 | −0.043 | 0.043 | 0.130 | 0.223 | 0.321 | 0.419 |

* **Linear alpha.** The 5-second mid-change forecast is
  E[Δmid₅ₛ] = −0.097 + 1.152·g* + 0.232·flow + 0.371·depth_imbalance, with in-sample R² = 0.266.
  Here *flow* is a continuous-time EWMA of signed aggressor volume, and *depth_imbalance* is
  (Q_b − Q_a)/(Q_b + Q_a) over the top five levels.

**Single out-of-sample session** (seed 2025). In the table:

* **Edge** is the average number of ticks earned per lot against the mid just before the fill.
* **mk(h)** is the mid move h seconds after the fill, signed in the market maker's favour.
* **O/T** is the order-to-trade ratio.

| Strategy | PnL (\$) | Max DD (\$) | Fills | Volume (lots) | Edge | mk(0.1s) | mk(1s) | mk(5s) | mk(30s) | mean \|inv\| | O/T |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Naive (join the touch) | −19,076 | 19,533 | 6,319 | 15,050 | 0.584 | 0.395 | 0.145 | −0.615 | −1.462 | 40.9 | 0.84 |
| Avellaneda–Stoikov | +259 | 139 | 905 | 2,356 | 1.112 | 0.499 | 0.309 | 0.003 | 0.005 | 2.1 | 8.96 |
| GLFT, mid | −12,587 | 12,667 | 5,794 | 13,739 | 0.610 | 0.411 | 0.132 | −0.576 | −1.255 | 23.8 | 2.14 |
| GLFT, size-weighted mid | −12,639 | 12,843 | 3,830 | 10,264 | 0.672 | 0.488 | 0.211 | −0.674 | −1.688 | 22.2 | 262.47 |
| GLFT, Stoikov micro-price | −6,598 | 6,974 | 3,724 | 9,204 | 0.776 | 0.512 | 0.188 | −0.599 | −1.070 | 17.6 | 1.26 |
| **GLFT, linear alpha** | **+2,531** | **1,207** | 2,798 | 6,567 | 0.527 | 0.480 | **0.535** | **0.895** | **+1.006** | 29.5 | 2.73 |

At the end of the session, the GLFT alpha maker's online calibration reads A = 32.0 /s,
k = 3.45 /tick and σ = 0.707 ticks/√s. The fitted intensity is steeper than the in-sample
estimate because the strategy's own quotes change which depths get hit.

**Robustness over 8 independent out-of-sample sessions.**

* **SR/session** is the mean over the standard deviation of session PnL. It is not annualised
  (see the note below).
* **PSR** is the Probabilistic Sharpe Ratio (Bailey & López de Prado 2012), P[true SR > 0],
  given 8 observations and their skewness and kurtosis.

| Strategy | PnL/h (\$) ± s.e. | SR/session | PSR | mk(30s) ± s.e. | Edge ± s.e. | Profitable sessions |
|---|---|---|---|---|---|---|
| Naive (join the touch) | −16,483 ± 1,232 | −4.73 | 0.000 | −1.339 ± 0.083 | 0.588 ± 0.005 | 0/8 |
| Avellaneda–Stoikov | +149 ± 40 | 1.32 | 0.989 | −0.142 ± 0.029 | 1.131 ± 0.003 | 7/8 |
| GLFT, mid | −13,078 ± 510 | −9.07 | 0.000 | −1.208 ± 0.060 | 0.606 ± 0.005 | 0/8 |
| GLFT, Stoikov micro-price | −6,654 ± 385 | −6.11 | 0.011 | −1.109 ± 0.062 | 0.743 ± 0.004 | 0/8 |
| **GLFT, linear alpha** | **+8,919 ± 1,375** | **2.29** | **1.000** | **+1.116 ± 0.132** | 0.535 ± 0.003 | **8/8** |

**Latency sensitivity** of GLFT with the alpha fair value, over 8 sessions for each setting. The
feed latency is 0.6 × the order latency.

| Order latency | PnL/h (\$) ± s.e. | SR/session | mk(30s) ± s.e. | Mean fills |
|---|---|---|---|---|
| 10 µs | 7,885 ± 895 | 3.12 | 1.104 ± 0.127 | 2,676 |
| 100 µs | 7,650 ± 782 | 3.46 | 1.049 ± 0.098 | 2,626 |
| 1 ms | 7,270 ± 761 | 3.38 | 0.986 ± 0.123 | 2,642 |
| 10 ms | 8,696 ± 896 | 3.43 | 1.040 ± 0.148 | 2,604 |
| 50 ms | 6,543 ± 1,089 | 2.13 | 1.160 ± 0.125 | 2,506 |
| 200 ms | 4,071 ± 827 | 1.74 | 0.562 ± 0.089 | 2,263 |

**Findings.**

1. **Joining the touch is dominated by adverse selection.** The naive maker earns 0.59 ticks per
   lot against the pre-fill mid, roughly half the one-tick spread. Within 30 seconds the mid has
   moved 1.3–1.5 ticks against it. The markout curve crosses zero between 1 s and 5 s, which is
   the time informed flow needs to move the mid toward the efficient price.
2. **The GLFT closed form inherits the problem.** Its optimal depths are measured from a fair
   price. When that fair price is the mid, GLFT quotes close to the touch in this large-tick
   market and is adversely selected like the naive maker. Inventory skew reduces its average
   position from 40.9 to 23.8 lots, but its markouts are almost unchanged.
3. **Avellaneda–Stoikov is profitable only because it trades rarely.** Its total spread is
   γσ²τ + (2/γ)·ln(1 + γ/k). With the calibrated parameters that keeps it behind the touch,
   giving 905 fills against 6,319 for the naive maker. It captures 1.1 ticks per lot with almost
   no adverse selection, but earns only \$149 ± 40 per hour.
4. **The Stoikov micro-price halves the loss but is not enough.** The micro-price conditions only
   on level-1 imbalance and spread. It improves edge from 0.61 to 0.74–0.78 ticks per lot, and
   cuts the loss from −\$13,078 to −\$6,654 per hour. The 30-second markout is still −1.1 ticks.
5. **A short-horizon forecast reverses adverse selection.** The fair value becomes mid + α̂,
   where α̂ combines the micro-price with signed-flow and multi-level depth features and is capped
   at 2 ticks. The maker then leans away from informed flow: it is filled mostly when the
   forecast says the fill is favourable. The 30-second markout becomes +1.12 ± 0.13 ticks per
   lot, and every one of the 8 sessions is profitable.
6. **Quote stability matters.** The size-weighted mid moves on every queue change. It triggers
   cancel/replace on nearly every update (O/T = 262) without improving markouts. Requote
   hysteresis cannot rescue a fair value that is this noisy.
7. **The edge is insensitive to latency below 10 ms, and halves by 200 ms.** The forecast horizon
   is 5 s, and the simulated market has no competing low-latency liquidity providers, so latency
   costs little until it becomes a meaningful fraction of the signal's decay time.

**Note on Sharpe ratios.** Each session is an independent draw from a stationary simulated
market, so annualising SR/session by √(252 × 6.5) ≈ 40.5 would satisfy the i.i.d. assumption by
construction. A real market has no such guarantee: regimes change and competitors adapt. The
annualised figure would describe the simulator more than the strategy, so it is not reported.
The backtester likewise reports no within-session Sharpe ratio, because 60 one-minute PnL
increments from one stationary hour cannot support an annual figure.

### 3.2 Empirical properties of the simulated market

The simulator is calibrated so that its output reproduces the stylized facts of electronic
limit-order markets. Source: `qm_microstructure 4 11`, a 4-hour session with 433,752 events,
137,800 trades and 301,535 lots traded.

**Mid-price returns** (in ticks):

| Horizon | Std | Skewness | Excess kurtosis | acf(r, 1) | acf(\|r\|, 1) |
|---|---|---|---|---|---|
| 1 s | 0.803 | −0.136 | 11.49 | 0.061 | 0.282 |
| 10 s | 3.332 | −0.025 | 1.31 | 0.165 | 0.068 |
| 60 s | 9.431 | 0.239 | 0.24 | 0.006 | −0.055 |
| 300 s | 19.922 | −0.050 | 0.22 | 0.037 | 0.189 |

The table shows three effects:

* **Aggregational Gaussianity.** Excess kurtosis decays from 11.5 at 1 s to 0.2 at 60 s.
* **Volatility clustering.** At 1 s, acf(|r|) = 0.28.
* **Little linear predictability.** acf(r, 1) is close to zero at 60 s.

The variance ratio is VR(60) = Var(r₆₀)/(60·Var(r₁)) = 2.30. Short-horizon returns are
positively autocorrelated because the mid adjusts to the efficient price gradually, through
informed order flow, rather than instantly. This is the price-discovery lag that makes the
alpha in §3.1 possible.

**Spread and book shape.** This is a large-tick market:

* The spread is 1 tick 74.7% of the time, 2 ticks 16.1%, 3 ticks 4.9% and 4 or more ticks 4.3%.
* Average depth at best + l is hump-shaped, as in Bouchaud, Mézard & Potters (2002): 24.1 /
  32.2 / 28.7 / 24.7 / 21.2 lots on the bid and 23.7 / 32.0 / 29.5 / 25.4 / 22.5 on the ask.
  Depth peaks one tick behind the touch.

**Order-flow clustering** (Hawkes MLE). The fit uses 84,558 aggressive orders with 2 marks (buy
and sell). EM converges in 147 iterations, taking 352 ms.

| Quantity | Estimate |
|---|---|
| Baseline μ (buy, sell) | 0.811, 0.797 /s |
| Decay β | 1.878 /s |
| Branching matrix G | [[0.719, 0.000], [0.000, 0.733]]; spectral radius 0.733 |
| Log-likelihood, Hawkes vs Poisson | 29,738.8 vs 6,516.2 (LR = 46,445 on 5 extra parameters) |
| Time-rescaled residual KS, Hawkes | buy D = 0.0074 (p = 0.020); sell D = 0.0055 (p = 0.146) |
| Time-rescaled residual KS, Poisson | buy D = 0.1775; sell D = 0.1864 (p < 10⁻¹⁰⁰) |

Self-excitation accounts for about 72% of aggressive orders. The Poisson null is rejected
overwhelmingly. The bivariate exponential Hawkes model fits sells but not quite buys (p = 0.02).
That is expected: the generator superposes Hawkes liquidity flow with state-dependent informed
flow, which no Hawkes process represents exactly.

**Volatility signature plot.** Realised variance of the mid per hour, against a latent efficient
price whose variance is 5,184 ticks²/h:

| Sampling interval | 0.1 s | 1 s | 5 s | 10 s | 30 s | 60 s | TSRV (K = 300) |
|---|---|---|---|---|---|---|---|
| RV per hour (ticks²) | 2,824.8 | 2,289.3 | 3,218.6 | 4,085.0 | 4,899.7 | 5,206.7 | **4,906.6** |

RV sampled every second captures only 44% of the efficient variance, because the mid is sticky
in a large-tick market. The Two-Scales Realised Variance (Zhang, Mykland & Aït-Sahalia 2005)
recovers 94.7% of it from 100 ms data. The Roll (1984) estimator gives an effective spread of
0.885 ticks from trade prices.

**Price impact of order-flow imbalance** (Cont, Kukanov & Stoikov 2014). The regression is
ΔP = β·OFI + ε over non-overlapping windows:

| Window | β (ticks/lot) | R², best level | R², 5-level integrated OFI |
|---|---|---|---|
| 1 s | 0.0194 | 0.260 | 0.597 |
| 10 s | 0.0230 | 0.685 | 0.784 |
| 60 s | 0.0257 | 0.823 | 0.874 |

Impact is linear in OFI. Integrating OFI over five levels (Xu, Gould & Howison 2019) more than
doubles the explained variance at 1 s.

### 3.3 Optimal execution

Almgren–Chriss liquidation of 1,000,000 shares over one day in 50 slices. The volatility and
impact parameters are those of the original paper's numerical example: σ = 0.95,
η = 2.5×10⁻⁶, γ = 2.5×10⁻⁷ and ε = 0.0625.

| λ (risk aversion) | E[cost] (\$) | sd[cost] (\$) | κT | Holdings at T/2 |
|---|---|---|---|---|
| 0 | 2,685,000 | 540,249 | 0.000 | 50.0% |
| 1×10⁻⁷ | 2,685,072 | 538,913 | 0.190 | 49.8% |
| 5×10⁻⁷ | 2,686,750 | 533,674 | 0.425 | 48.9% |
| 1×10⁻⁶ | 2,691,771 | 527,347 | 0.601 | 47.8% |
| 5×10⁻⁶ | 2,817,298 | 484,224 | 1.344 | 40.5% |
| 2×10⁻⁵ | 3,743,114 | 390,058 | 2.688 | 24.4% |

At λ = 10⁻⁶, a 20,000-path Monte-Carlo simulation of the implementation shortfall gives a mean
of \$2,688,634 (closed form \$2,691,771) and a standard deviation of \$523,724 (closed form
\$527,347).

### 3.4 Derivatives pricing and volatility

Source: `qm_pricing`. Full method descriptions are in [docs/PRICING.md](docs/PRICING.md).

**Heston: Fourier-cosine expansion against independent references.** The parameters are
v₀ = 0.04, κ = 1.5, θ = 0.04, σ = 0.8 and ρ = −0.75, which violate the Feller condition.

| Strike | COS (N = 1,024) | Gil-Pelaez quadrature | \|diff\| | QE Monte Carlo ± s.e. | Implied vol |
|---|---|---|---|---|---|
| 70 | 0.96040292 | 0.96040292 | 5.4e-10 | 0.948578 ± 0.0107 | 28.07% |
| 85 | 2.32913404 | 2.32913404 | 5.4e-10 | 2.313520 ± 0.0172 | 22.18% |
| 100 | 7.45174270 | 7.45174270 | 5.4e-10 | 7.451798 ± 0.0148 | 16.25% |
| 115 | 1.04584672 | 1.04584672 | 5.4e-10 | 1.039531 ± 0.0077 | 11.93% |
| 130 | 0.11814031 | 0.11814031 | 5.4e-10 | 0.115649 ± 0.0031 | 12.15% |

COS converges exponentially. The error at K = 90 is 2.7e-1 at N = 32, then 5.5e-2, 3.7e-4,
1.1e-4 and 6.6e-8, reaching 5.4e-10 at N = 1,024. On the Fang & Oosterlee (2008) benchmark,
COS and the quadrature reference agree to 5×10⁻¹⁰ at 5.7851554344. The published value is
5.785155450.

**Heston calibration** to 35 implied-vol quotes with 5 bp Gaussian noise, by bounded
Levenberg–Marquardt on vega-normalised residuals. It takes 51 iterations and 289 ms. Truth
against fitted: v₀ 0.0320 / 0.0320, κ 2.100 / 2.070, θ 0.0500 / 0.0502, σ 0.620 / 0.617,
ρ −0.680 / −0.6805. The implied-vol RMSE is 4.52 bp, below the 5 bp noise floor.

**Variance reduction** for an arithmetic Asian call with 16 fixings:

| Estimator | Price ± s.e. | Variance reduction per unit cost |
|---|---|---|
| Plain Monte Carlo, 200k paths | 8.374234 ± 0.028308 | 1.0× |
| Antithetic | 8.348486 ± 0.021220 | 1.8× |
| Antithetic + geometric-Asian control variate | 8.341939 ± 0.001189 | 566.7× |
| RQMC Sobol′, incremental construction (16 × 8,192) | 8.342660 ± 0.002843 | 151.3× |
| RQMC Sobol′ + Brownian bridge | 8.342187 ± 0.001462 | 571.7× |

The Brownian bridge sends the dominant variance directions to the best-distributed Sobol′
coordinates. That makes RQMC 3.8× more efficient than incremental path construction.

**American put** (S = 36, K = 40, r = 6%, σ = 20%, T = 1; Longstaff & Schwartz 2001, Table 1):

| Method | Price |
|---|---|
| European (Black–Scholes) | 3.84431 |
| Leisen–Reimer, 51 / 201 / 1,001 steps | 4.47673 / 4.48431 / 4.48619 |
| Cox–Ross–Rubinstein, 51 / 201 / 1,001 steps | 4.49145 / 4.48730 / 4.48663 |
| Longstaff–Schwartz, Laguerre basis, 50 dates, 200k paths | 4.47176 ± 0.00428 (paper: 4.472) |
| Longstaff–Schwartz, monomial basis | 4.47152 ± 0.00428 |

The early-exercise premium is 0.64188. LSM is biased low, because its exercise policy is
estimated and therefore sub-optimal.

**Rough Bergomi** (H = 0.07, η = 1.9, ρ = −0.9, ξ₀ = 0.0235), simulated with the hybrid scheme
using 128 steps and 60,000 paths. Rough volatility predicts an ATM skew that scales as
T^(H−1/2) = T^(−0.43):

| Maturity T | 0.02 | 0.08 | 0.32 | 1.28 |
|---|---|---|---|---|
| ATM skew \|∂σ/∂k\| | 0.9219 | 0.4947 | 0.2653 | 0.1388 |
| Local log-log slope | | −0.449 | −0.449 | −0.467 |

The simulated term structure follows the power law over two orders of magnitude in maturity.
That is the empirical feature diffusive stochastic-volatility models cannot reproduce.

**Smile models and arbitrage.**

* **SABR.** A fit with β = 0.5 recovers α = 0.04507, ρ = −0.3004 and ν = 0.5475 against truth
  0.045 / −0.300 / 0.550, with a residual RMSE of 2.32 bp.
* **SVI.** Fits to four Heston maturity slices have RMSE(w) between 7.8e-5 and 2.6e-4. All
  slices are free of butterfly arbitrage (min g(k) between 0.225 and 0.261) and of calendar
  arbitrage between slices.
* **Arbitrage detection.** The Durrleman detector flags the Gatheral–Jacquier counter-example:
  min g = −0.0329 at k = 0.879.
* **SSVI.** A power-law SSVI surface (ρ = −0.55, η = 0.85, γ = 0.40) satisfies both sufficient
  no-arbitrage conditions, and its Dupire local volatility is computed directly from total
  implied variance.

### 3.5 Statistical arbitrage

Source: `qm_statarb`, seed 2718. The data are synthetic markets with known ground truth, so
estimators can be scored against the true parameters. Details are in
[docs/STATARB_RISK.md](docs/STATARB_RISK.md).

**Cointegration diagnostics.** The pair is simulated with a hedge ratio that drifts as a random
walk.

| Test | Statistic | p-value | 5% critical value | Decision |
|---|---|---|---|---|
| ADF, x (constant, AIC lags) | −2.1990 | 0.2066 | −2.8627 | unit root not rejected |
| ADF, y | −2.4010 | 0.1415 | −2.8627 | unit root not rejected |
| ADF, true spread | −10.1411 | 0.0000 | −2.8627 | stationary |
| Engle–Granger y ~ x, first 500 days | −3.9622 | 0.0081 | −3.3484 | cointegrated (β̂ = 1.399) |
| Engle–Granger y ~ x, first 2,520 days | −4.7582 | 0.0004 | −3.3386 | cointegrated (β̂ = 1.472) |
| Engle–Granger y ~ independent random walk | −2.4294 | 0.3111 | −3.3386 | not cointegrated |

Johansen's test on (y, x, independent walk) selects cointegration rank 1. The trace statistic is
36.96 against a 95% quantile of 29.80 for rank 0, and 10.73 against 15.49 for rank ≤ 1. The
exact OU MLE on the true spread gives a half-life of 8.48 days (true 8.31). The Lo–MacKinlay
VR(10) is 0.729 with robust z* = −3.98, and the DFA exponent is 0.299.

**Kalman-filter pairs trading** (2 bps costs, trading after a 500-day calibration window):

| Model | Sharpe | Sortino | CAGR | Max DD | Trades | PSR | DSR | Sharpe 95% CI (stationary bootstrap) |
|---|---|---|---|---|---|---|---|---|
| **Latent AR(1) spread, walk-forward MLE** | **1.48** | 2.37 | 3.98% | 2.43% | 49 | 1.000 | 0.999 | [0.94, 1.99] |
| Latent AR(1) spread, single calibration | 0.29 | 0.41 | 0.98% | 3.37% | 15 | 0.791 | 0.404 | [−0.25, 0.80] |
| Random-walk coefficients, MLE noise | −0.41 | −0.58 | −0.96% | 10.26% | 428 | 0.122 | 0.013 | [−1.00, 0.15] |
| Random-walk coefficients, hand-tuned noise | 1.38 | 2.28 | 3.02% | 2.32% | 99 | 1.000 | 0.998 | [0.91, 1.86] |

**Finding.** The textbook dynamic hedge-ratio model, y = α_t + β_t·x with random-walk
coefficients, fails when its noise variances are estimated by maximum likelihood. The
likelihood is maximised by letting α_t absorb the persistent spread. One-step-ahead forecasts
are then excellent, but no residual is left to trade, and the Sharpe ratio is −0.41.

Modelling the spread as its own AR(1) state, y = α + β_t·x + s_t + e_t with s_t = φ·s_{t−1} + η_t,
separates mean reversion from hedge-ratio drift through their different dynamics. Over 32
walk-forward recalibrations this model estimates φ = 0.941 (true 0.92), and it matches the
hand-tuned model without hand tuning.

The hedge-ratio drift variance q_β is weakly identified on 750 observations. Its MLE collapses
to zero (3×10⁻¹⁶ against a true 4×10⁻⁶). Re-anchoring (α, β) to OLS on the trailing window at
each recalibration keeps the mean absolute hedge-ratio error at 0.032.

**Avellaneda–Lee (2010) PCA residual reversion.** The universe has 60 names, 3 statistical
factors and 1,500 days, with idiosyncratic OU components where κ ∈ [8, 30] per year:

| s-score entry threshold | Sharpe, 0 bps | Sharpe, 5 bps | DSR, 5 bps | Sharpe 95% CI, 5 bps |
|---|---|---|---|---|
| 1.00 | 2.36 | 1.38 | 0.960 | [0.71, 2.05] |
| 1.25 | 2.45 | 1.61 | 0.988 | [0.95, 2.36] |
| 1.50 | 2.44 | 1.67 | 0.992 | [1.03, 2.31] |

The Deflated Sharpe Ratio (Bailey & López de Prado 2014) corrects each Sharpe for the six
configurations tried. At the paper's threshold of 1.25:

* about 21 positions are open on average;
* three factors explain 35.7% of the variance;
* the median residual half-life is 5.1 days;
* turnover is 0.27 per day.

Both strategies are tested to show no edge on independent random walks.

### 3.6 Portfolio construction and risk

Source: `qm_risk`, seed 7.

**Covariance estimation in high dimensions.** The table gives the true volatility of the
global minimum-variance portfolio built from each estimator, for N = 100 assets. The oracle,
which knows the true covariance, achieves 11.645%.

| T (days) | Sample covariance | Ledoit–Wolf (identity) | Ledoit–Wolf (constant correlation) | Marchenko–Pastur clipping |
|---|---|---|---|---|
| 120 | 28.156% (cond 10,770) | 15.522% (δ = 0.072) | 14.503% (δ = 0.417) | **14.292%** (cond 182) |
| 250 | 14.873% | 14.000% | **13.508%** | 13.704% |
| 1,000 | 12.269% | 12.242% | **12.231%** | 13.176% |

When N/T approaches 1, the sample covariance's estimation error dominates. The optimiser
concentrates on spurious low-variance directions, and true risk is 2.4× the oracle. Shrinkage
and random-matrix denoising remove most of that excess. With abundant data (T = 1,000)
eigenvalue clipping discards real structure and becomes the worst of the four estimators.

**Allocation** on a 30-asset, 5-sector universe, estimated on 500 days and evaluated on the next
500 days:

| Portfolio | Out-of-sample vol | True vol | Max weight | Max risk contribution / average |
|---|---|---|---|---|
| Equal weight | 17.20% | 17.04% | 0.033 | 1.25 |
| Inverse volatility | 16.94% | 16.79% | 0.049 | 1.20 |
| Minimum variance | 14.95% | 14.91% | 0.370 | 11.11 |
| Minimum variance, long-only | 15.58% | 15.43% | 0.288 | 8.64 |
| Equal risk contribution | 16.97% | 16.78% | 0.045 | **1.00** |
| Hierarchical risk parity | 16.64% | 16.49% | 0.084 | 1.97 |

HRP's quasi-diagonalisation recovers the five sector blocks exactly from the correlation
structure.

**VaR model risk.** Rolling one-day 99% VaR on 3,500 days of GJR-GARCH returns with fat-tailed
shocks (annual volatility 13.5%, excess kurtosis 3.27), backtested over 2,500 days:

| Model | Exceptions | Rate (target 1%) | Avg VaR | Avg ES | Kupiec p | Christoffersen independence p | Conditional coverage p |
|---|---|---|---|---|---|---|---|
| Historical, 1,000 days | 27 | 1.08% | 2.177% | 2.830% | 0.692 | 0.298 | 0.537 |
| Gaussian, 1,000 days | 41 | 1.64% | 1.945% | 2.231% | **0.003** | 0.181 | **0.005** |
| Cornish–Fisher, 1,000 days | 18 | 0.72% | 2.467% | 3.389% | 0.139 | 0.609 | 0.293 |
| Historical, 250 days | 44 | 1.76% | 1.991% | 2.428% | **0.0006** | 0.209 | **0.001** |
| Filtered HS, GARCH(1,1) | 27 | 1.08% | 2.019% | 2.406% | 0.692 | 0.443 | 0.688 |
| Filtered HS, GJR-GARCH(1,1) | 22 | 0.88% | 2.000% | 2.375% | 0.538 | 0.532 | 0.681 |

The Gaussian model under-covers fat tails. Short-window historical simulation lags volatility
regimes. Filtered historical simulation scales standardised residuals by today's conditional
volatility. It reaches nominal coverage while holding less average capital than the 1,000-day
historical model.

**Tail shape at equal covariance.** Monte-Carlo VaR of a 5-asset portfolio under Gaussian and
multivariate Student-t(4) returns with the same covariance:

| Confidence | Gaussian VaR / ES | Student-t(4) VaR / ES |
|---|---|---|
| 95% | 2.144% / 2.708% | 1.965% / 2.966% |
| 99% | 3.070% / 3.517% | 3.509% / 4.841% |
| 99.9% | 4.095% / 4.463% | 6.606% / 8.791% |

The fat-tailed model is less risky at 95% but 61% riskier at 99.9%. Matching volatility does not
match tail risk.

---

## 4. Methods

The equations below are the ones implemented. Notation follows the cited papers.

### 4.1 Numerical core

* **Random numbers.** xoshiro256** seeded by SplitMix64, with `jump()` giving 2¹²⁸ independent
  streams. Normals use the Marsaglia polar method. Poisson draws use Hörmann's PTRS for means
  of 10 or more and Knuth's multiplication method below that. Bounded integers use Lemire's
  multiply-shift.
* **Special functions.**
  * Normal CDF via `erfc`, accurate in both tails.
  * Inverse normal CDF by Acklam's rational approximation followed by one Halley step, accurate
    to near machine precision.
  * Regularised incomplete beta and gamma functions by Lentz continued fractions.
  * Student-t and χ² distributions.
* **Linear algebra.**
  * Cholesky and LU with partial pivoting.
  * Jacobi eigen-decomposition of symmetric matrices, with eigenvalues sorted.
  * Householder QR least squares.
  * Nearest symmetric positive-definite repair.
* **Optimisation.**
  * Brent root finding and bracketed Newton.
  * Golden-section search.
  * Adaptive Nelder–Mead (Gao & Han 2012).
  * Levenberg–Marquardt with Nielsen damping updates and box constraints by projection.

### 4.2 Matching engine

| Component | Design | Cost |
|---|---|---|
| Price levels | Dense ladder indexed by integer tick within a fixed band | O(1) |
| Queue at a level | Intrusive doubly linked FIFO (price-time priority) | O(1) add, cancel and fill |
| Best price after a level empties | 3-level hierarchical bitset (64³ = 262,144 ticks), using `tzcnt`/`lzcnt` | O(1): three word scans |
| Order lookup | Open addressing, Fibonacci hashing, linear probing, backward-shift deletion (no tombstones) | O(1) expected |
| Memory | Fixed-capacity object pool with an intrusive free list; no allocation on the hot path | O(1) |
| Event dispatch | Listener as a template parameter, statically dispatched; `NullListener` costs nothing | — |

* **Order types.** Limit (GTC); Market; IOC; FOK, which is pre-checked against executable
  liquidity; PostOnly, which is rejected if it would cross.
* **Self-trade prevention.** The resting order is cancelled.
* **Amendments.** A quantity reduction keeps queue priority. A price change is a cancel/replace
  and loses it.
* **Queue position.** `queue_ahead(id)` returns an order's exact place in its queue.

**Correctness.** Each order type has unit tests. A randomized differential test runs 20,000
random limit, IOC and cancel operations through the engine and through a brute-force reference
matcher. It requires identical trade sequences (maker, taker, price and quantity) and identical
depth at every price after every operation. The bitset and the hash map have their own
brute-force cross-checks.

### 4.3 Hawkes processes

A D-dimensional Hawkes process with exponential kernels has conditional intensity

```math
\lambda_i(t) = \mu_i + \sum_{j=1}^{D} \sum_{t^j_k < t} \alpha_{ij}\, e^{-\beta_{ij}(t - t^j_k)}.
```

The branching matrix is $G_{ij} = \alpha_{ij}/\beta_{ij}$. The process is stationary if and only
if the spectral radius $\rho(G) < 1$, which is computed by power iteration. The stationary
intensity is then $\bar\lambda = (I - G)^{-1}\mu$.

* **Simulation.** Ogata (1981) thinning, using the current total intensity as the dominating
  rate. This is valid because exponential kernels only decay between events.
* **Likelihood.** The exact log-likelihood is
  $\ell = \sum_i \big[\sum_k \log\lambda_i(t^i_k) - \int_0^T \lambda_i(s)\,ds\big]$. It is
  evaluated in O(N·D²) with the recursion of Ozaki (1979).
* **Estimation.** Expectation–maximisation (Veen & Schoenberg 2008; Lewis & Mohler 2011) with a
  shared decay β. The E-step sufficient statistics come from two recursions, so the N×N
  branching probabilities are never formed:

```math
R_{ij} \leftarrow e^{-\beta\Delta}\,R_{ij}, \qquad
U_{ij} \leftarrow e^{-\beta\Delta}\,(U_{ij} + \Delta\,R_{ij}),
```

  Here R accumulates $\sum e^{-\beta(t - t_l^j)}$ and U accumulates
  $\sum (t - t_l^j)\,e^{-\beta(t - t_l^j)}$. The M-step updates μ, α and β in closed form.
* **Goodness of fit.** By the time-rescaling theorem (Brown et al. 2002), the compensator
  increments $\tau_k = \int_{t_{k-1}}^{t_k}\lambda_i(s)\,ds$ are i.i.d. Exp(1) under the
  correct model. They are tested with Kolmogorov–Smirnov.

### 4.4 Agent-based market simulator

The simulator superposes four mechanisms. Each one reproduces a documented empirical feature.

| Mechanism | Model | Default parameters | Empirical motivation |
|---|---|---|---|
| Liquidity flow | 4-d Hawkes over {market buy, market sell, limit buy, limit sell} | μ = (0.5, 0.5, 4, 4)/s, β = 3/s. Self-excitation 0.30 for market orders and 0.20 for limit orders; market → opposite-side limit 0.40 | Herding and book resilience (Large 2007; Bacry, Mastromatteo & Muzy 2015) |
| Placement | Distance behind the same-side best is Pareto; improves inside a wide spread with probability 0.25 | Tail index 0.8, scale 1.5 ticks, maximum 30 ticks | Power-law placement (Bouchaud, Mézard & Potters 2002; Zovko & Farmer 2002) |
| Cancellation | Each resting order dies at rate δ, sampled exactly by thinning a lazily pruned id list | δ = 0.04 /s per order | Zero-intelligence order books (Smith, Farmer, Gillemot & Krishnamurthy 2003) |
| Informed flow | Latent efficient price F_t is a Brownian motion. Informed IOC limits capped at F arrive at a rate proportional to the mispricing beyond a threshold | σ_F = 1.2 ticks/√s; 3 orders/s per tick beyond 0.5 ticks | Price discovery and adverse selection (Glosten–Milgrom, Kyle) |

Order sizes are lognormal: means of 4 lots for limits, 3 for market orders and 4 for informed
orders. Throughput is about 4.4–5.1 million events per second, 145,000–170,000× real time.

### 4.5 Microstructure signals

* **Micro-price** (Stoikov 2018). The state is x = (imbalance bucket, spread). It is modelled as
  a Markov chain estimated from fixed-interval book samples, and symmetrised under
  I → 1 − I, ΔM → −ΔM:

```math
P^{\text{micro}} = M + g^*(I,S), \qquad g^* = \sum_{i\ge 0} B^{\,i} g_1, \qquad
g_1 = (\mathbf{1} - Q)^{-1} R\,K, \qquad B = (\mathbf{1} - Q)^{-1} T,
```

  * Q is the transition matrix restricted to moves where the mid does not change.
  * R gives the probabilities that the mid moves by each k ∈ K.
  * T gives the transitions in which the mid moved.

* **Order-flow imbalance** (Cont, Kukanov & Stoikov 2014). The per-event contribution at a
  level is

```math
e_n = \mathbb{1}\{P^b_n \ge P^b_{n-1}\}q^b_n - \mathbb{1}\{P^b_n \le P^b_{n-1}\}q^b_{n-1}
    - \mathbb{1}\{P^a_n \le P^a_{n-1}\}q^a_n + \mathbb{1}\{P^a_n \ge P^a_{n-1}\}q^a_{n-1}.
```

  OFI over a window is $\sum e_n$, accumulated per level and as an integrated multi-level sum
  (Xu, Gould & Howison 2019).
* **VPIN** (Easley, López de Prado & O'Hara 2012). It uses equal-volume buckets and bulk-volume
  classification, $V^B = V\,\Phi(\Delta P/\sigma_{\Delta P})$, and averages
  $|V^S - V^B|/V$ over a rolling window of buckets.
* **Realised measures.**
  * Realised variance and the signature plot.
  * Bipower variation, $\frac{\pi}{2}\sum |r_i||r_{i-1}|$, which is robust to jumps
    (Barndorff-Nielsen & Shephard 2004).
  * Two-Scales RV, $\text{TSRV} = \overline{RV}^{(K)} - \frac{\bar n}{n} RV^{(\text{all})}$
    (Zhang, Mykland & Aït-Sahalia 2005).
  * The microstructure-noise variance estimate $RV/(2n)$.
  * The Roll (1984) spread, $\,2\sqrt{-\text{Cov}(\Delta p_t, \Delta p_{t-1})}$.
* **Linear alpha.** The features are:
  * the micro-price adjustment g*;
  * a continuous-time EWMA of signed aggressor volume;
  * top-5 depth imbalance.

  The target is the 5-second mid change, fit by OLS. The same `AlphaFeatures` object computes
  the features during fitting and during live quoting, so research and trading cannot diverge.

### 4.6 Market making and execution

* **Avellaneda & Stoikov (2008).** For inventory q, the reservation price and total spread are

```math
r = s - q\,\gamma\sigma^2\tau, \qquad \delta^a + \delta^b = \gamma\sigma^2\tau + \frac{2}{\gamma}\ln\!\Big(1 + \frac{\gamma}{k}\Big).
```

* **Guéant, Lehalle & Fernandez-Tapia (2013).** These are the asymptotic closed-form quotes of
  the infinite-horizon problem with fill intensity $\Lambda(\delta) = A e^{-k\delta}$:

```math
\delta^b(q) = c_1 + \tfrac{2q+1}{2}c_2, \quad \delta^a(q) = c_1 - \tfrac{2q-1}{2}c_2, \quad
c_1 = \tfrac{1}{\gamma}\ln\!\Big(1+\tfrac{\gamma}{k}\Big), \quad
c_2 = \sqrt{\tfrac{\sigma^2\gamma}{2Ak}\Big(1+\tfrac{\gamma}{k}\Big)^{1+k/\gamma}}.
```

  The quotes are placed around a pluggable fair value: the mid, the size-weighted mid, the
  Stoikov micro-price, or the mid plus the linear alpha capped at ±2 ticks. Quotes are rounded
  to ticks, protected against crossing, and posted post-only. Cancel/replace has hysteresis.
* **Online calibration.**
  * For each aggressive order, the estimator records the deepest level it reaches relative to
    the pre-trade mid.
  * Λ(δ) on a depth grid is the rate at which orders reach depth ≥ δ.
  * (A, k) come from weighted log-linear least squares, re-fit every 60 s.
  * σ is an EWMA of squared mid increments.
* **Almgren & Chriss (2000).** For temporary impact η, permanent impact γ, fixed cost ε,
  volatility σ and risk aversion λ, the optimal holdings are

```math
x_j = X\,\frac{\sinh\big(\kappa(T - t_j)\big)}{\sinh(\kappa T)}, \qquad
\frac{2}{\tau^2}\big(\cosh(\kappa\tau) - 1\big) = \frac{\lambda\sigma^2}{\tilde\eta}, \qquad
\tilde\eta = \eta - \tfrac{1}{2}\gamma\tau.
```

  The code also gives the expected cost, the variance and the efficient frontier in closed
  form, plus a Monte-Carlo shortfall simulator for validation.

### 4.7 Backtester

The backtester interleaves simulator events, strategy order arrivals, delayed market data and
delayed execution reports on one event clock.

* **Order path.** An order sent at time t reaches the matching engine at t + order latency.
  Fills and acknowledgements are produced by the engine and reach the strategy after the feed
  latency.
* **Market data.** It is conflated L2. The strategy receives the newest depth snapshot that is at
  least feed-latency old, together with the trade prints since its last update.
* **Strategy view.** Position, cash and order state change only when the corresponding report
  arrives, so the strategy never sees the true state early. A local pre-trade check enforces a
  maximum position.
* **Truth accounting.** The backtester keeps independent truth-side accounting of cash,
  position, fees and rebates, marked to the true mid. A test checks the identity
  PnL = cash + position × mid − fees.
* **Diagnostics.**
  * PnL and inventory paths, maximum drawdown, fills split into maker and taker, and volume.
  * Spread capture against the pre-fill mid.
  * Markouts at 0.1, 1, 5 and 30 s: the adverse-selection curve.
  * Order-to-trade ratio and number of market-data updates.

### 4.8 Derivatives pricing

* **Black–Scholes–Merton, Black-76 and Bachelier.** Prices and eight Greeks, including vanna and
  volga, are computed on the forward with `erfc`-based CDFs.
* **Implied volatility.** The quote is mapped to the out-of-the-money option. The initial guess
  is Corrado–Miller. The solver is safeguarded Newton on $\log C(\sigma) - \log C^*$, which is
  concave in σ for OTM options, with a Brent fallback. Prices outside no-arbitrage bounds are
  rejected.
* **Heston (1993).**
  * **Characteristic function.** The "little trap" form of Albrecher et al. (2007), which never
    crosses the branch cut of the complex logarithm.
  * **COS expansion** (Fang & Oosterlee 2008). It works on the truncation range
    $[c_1 - L\sqrt{c_2 + \sqrt{c_4}},\; c_1 + L\sqrt{c_2 + \sqrt{c_4}}]$ with L = 12. The cumulants
    come from the cumulant generating function. Puts are priced directly and calls by parity.
  * **Reference.** Gil-Pelaez inversion by composite Gauss–Legendre quadrature.
  * **Calibration.** Bounded Levenberg–Marquardt on vega-normalised residuals.
* **Monte Carlo.**
  * **GBM.** Exact simulation with antithetics.
  * **Asian options.** A geometric-Asian control variate with the optimal coefficient (Kemna &
    Vorst 1990).
  * **Heston.** Andersen's (2008) QE scheme with the martingale-corrected drift.
  * **RQMC.** Sobol′ points with Joe–Kuo direction numbers in 1,024 dimensions, in Gray-code
    order, randomised by independent digital shifts, with Brownian-bridge path construction.
* **American options.**
  * Leisen–Reimer binomial trees with Peizer–Pratt inversion.
  * Cox–Ross–Rubinstein trees.
  * Longstaff–Schwartz regression on in-the-money paths, using Laguerre or monomial bases solved
    by Householder QR.
* **SABR.** The Hagan et al. (2002) expansion and the Obloj (2008) correction. Calibration fixes
  β and fits (α, ρ, ν), with restarts across the ρ–ν ridge.
* **Rough Bergomi** (Bayer, Friz & Gatheral 2016). The model is
  $V_t = \xi_0 \exp\big(\eta\widetilde W_t - \tfrac{\eta^2}{2}\operatorname{Var}\widetilde W_t\big)$
  with $\widetilde W_t = \sqrt{2H}\int_0^t (t-s)^{H-1/2}dW_s$. It is simulated with the hybrid
  scheme of Bennedsen, Lunde & Pakkanen (2017) with κ = 1:
  * the most recent cell is integrated exactly through a correlated Gaussian pair;
  * older cells use a Riemann sum at the optimal evaluation points;
  * the discrete compensator is exact, so $E[V_t] = \xi_0$ holds with no discretisation bias.

### 4.9 Volatility surfaces

* **Raw SVI** (Gatheral 2004). In total implied variance,
  $w(k) = a + b\big(\rho(k-m) + \sqrt{(k-m)^2 + \sigma^2}\big)$. Calibration is quasi-explicit
  (Zeliade 2009). For fixed (m, σ) the slice is linear in (a, d, c) and solved exactly on the
  cone c ≥ |d|. An outer multi-start Nelder–Mead then searches (m, log σ).
* **Butterfly arbitrage.** The test is Durrleman's condition

```math
g(k) = \Big(1 - \frac{k\,w'}{2w}\Big)^2 - \frac{w'^2}{4}\Big(\frac{1}{w} + \frac{1}{4}\Big) + \frac{w''}{2} \ \ge\ 0 .
```

  **Calendar arbitrage** requires $w_{T_2}(k) \ge w_{T_1}(k)$ for $T_2 > T_1$.
* **SSVI** (Gatheral & Jacquier 2014). It uses the power-law curvature
  $\varphi(\theta) = \eta\,\theta^{-\gamma}(1+\theta)^{\gamma - 1}$, with the sufficient
  conditions of Theorems 4.1 and 4.2.
* **Dupire local variance** from total implied variance:
  $\sigma^2_{\text{loc}}(k, T) = \partial_T w / g(k)$.

### 4.10 Econometrics

* **OLS.** Solved by Householder QR. Covariances are classical, White HC0 and Newey–West HAC
  with the automatic Bartlett bandwidth $\lfloor 4(n/100)^{2/9}\rfloor$. AIC and BIC are
  reported.
* **Augmented Dickey–Fuller.** The regression is
  $\Delta y_t = \gamma y_{t-1} + \sum_{i=1}^{p}\delta_i\Delta y_{t-i} + c + \beta t + \varepsilon_t$.
  The maximum lag follows Schwert. The lag is selected by AIC or BIC on a common sample. Critical
  values come from MacKinnon (2010) response surfaces, and p-values from MacKinnon (1994).
* **Cointegration.**
  * **Engle–Granger.** The residual ADF statistic is compared with MacKinnon N = k + 1 surfaces.
  * **Johansen.** A VECM with unrestricted constant, solved as the symmetric eigenproblem
    $L^{-1}S_{10}S_{00}^{-1}S_{01}L^{-\top}$ with $S_{11} = LL^\top$. It reports trace and
    maximum-eigenvalue statistics against Osterwald-Lenum quantiles.
* **Mean reversion.**
  * The Lo–MacKinlay variance ratio, with homoskedastic z and heteroskedasticity-robust z*.
  * The Hurst exponent by rescaled range with Anis–Lloyd correction.
  * DFA-1.
  * The exact Ornstein–Uhlenbeck MLE through its AR(1) representation $b = e^{-\theta\Delta t}$.
* **GARCH(1,1) and GJR-GARCH(1,1).** The variance recursion is

```math
\sigma_t^2 = \omega + \big(\alpha + \gamma\,\mathbb{1}\{\varepsilon_{t-1} < 0\}\big)\varepsilon_{t-1}^2 + \beta\,\sigma_{t-1}^2 .
```

  The fit is a Gaussian QMLE in an unconstrained reparametrisation that guarantees positivity
  and $\alpha + \gamma/2 + \beta < 1$. The optimiser is a multi-start Nelder–Mead with a polish.
  Standard errors come from the numerical Hessian.
* **Kalman filtering.**
  * The filter uses the Joseph-form update and accumulates the exact prediction-error
    log-likelihood.
  * The Rauch–Tung–Striebel smoother is included.
  * The latent-spread pairs model is
    $y_t = \alpha + \beta_t x_t + s_t + e_t$, $\beta_t = \beta_{t-1} + u_t$,
    $s_t = \phi s_{t-1} + \eta_t$. Its likelihood uses an allocation-free three-state filter at
    about 52 million steps/s.
* **Gaussian hidden Markov models** (§2.6).
  * The model is $r_t \mid z_t = i \sim N(\mu_i, \sigma_i^2)$, where $z_t$ is a Markov chain
    with transition matrix $A$.
  * The scaled forward–backward recursions give the filtered probabilities
    $P(z_t \mid r_{1:t})$, the smoothed probabilities $P(z_t \mid r_{1:T})$ and the exact
    log-likelihood $\sum_t \log c_t$.
  * Viterbi decoding works in log space.
  * Baum–Welch EM runs from several starts, with a variance floor in the M-step.
  * Each regime's expected spell is $1/(1 - a_{ii})$, and the long-run shares are the
    stationary distribution of $A$.
  * The next-day VaR is the quantile of the Gaussian mixture with weights
    $\pi_{t+1} = \pi_{t \mid t} A$, found by Brent's method.

### 4.11 Statistical arbitrage and performance statistics

* **Vectorised backtester.** Weights chosen at the close of day t earn
  $R_{t+1} = \sum_i w_{t,i} r_{t+1,i} - c\sum_i |w_{t,i} - w_{t-1,i}|$.
* **Kalman pairs.** Entry, exit and stop bands are applied to the filtered spread z-score. The
  position is dollar-hedged with β̂, scaled to unit gross exposure, and does not trade during
  the calibration window.
* **Avellaneda–Lee.** Eigenportfolios are taken from the trailing correlation matrix and scaled
  by 1/σᵢ. A 60-day residual regression is followed by an AR(1)/OU fit, which rejects
  κ < 252/30. The s-score is $s = (X_T - (m - \bar m))/\sigma_{eq}$. Positions open at ±1.25 and
  close at −0.5 / +0.75, each factor-neutral.
* **Probabilistic Sharpe Ratio** (Bailey & López de Prado 2012):

```math
\widehat{\text{PSR}}(SR^*) = \Phi\!\left(\frac{(\widehat{SR} - SR^*)\sqrt{n-1}}{\sqrt{1 - \hat\gamma_3\widehat{SR} + \frac{\hat\gamma_4 - 1}{4}\widehat{SR}^2}}\right).
```

* **Deflated Sharpe Ratio** (Bailey & López de Prado 2014). It is the PSR evaluated at the
  expected maximum Sharpe of N unskilled trials,
  $SR^* = \sqrt{V[\widehat{SR}]}\big((1-\gamma_E)\Phi^{-1}(1 - 1/N) + \gamma_E\Phi^{-1}(1 - 1/(Ne))\big)$,
  where γ_E is the Euler–Mascheroni constant. The module also gives the Minimum Track Record
  Length, and confidence intervals from the stationary bootstrap of Politis & Romano (1994).
* **Probability of backtest overfitting** (§2.5). Combinatorially symmetric cross-validation
  works on a T × N matrix of returns, cut into S equal blocks.
  * For each of the $\binom{S}{S/2}$ in-sample halves J, the setting $n^*$ with the best
    in-sample Sharpe ratio gets an out-of-sample relative rank
    $\bar\omega = \text{rank}/(N+1)$, and its logit is $\lambda = \ln(\bar\omega/(1-\bar\omega))$.
  * PBO is the share of splits with $\lambda \le 0$.
  * Each split also gives the out-of-sample Sharpe ratio of $n^*$ against its in-sample one,
    for the degradation regression and the probability of an out-of-sample loss.
* **Trading rules.** Each rule maps closes up to day t to weights for day t + 1, with
  exponentially weighted volatility scaling (half-life in days) where the paper uses it, and a
  stated warm-up after which every setting in a grid starts on the same day.
* **Money-weighted return.** It is the rate r that solves
  $\sum_k CF_k (1+r)^{-(d_k - d_0)/365} = 0$ over the investor's dated flows, with the final
  value as the last flow. The solver works in y, the log growth over the whole span, so that
  each flow is discounted by $e^{-y s_k}$, with $s_k$ its fraction of the span. It scans
  y ∈ [−20, 20] in steps of 0.05 and refines every sign change with Brent's method. With
  several roots, which non-conventional flow patterns can have, it reports the one closest to a
  zero return. Modified Dietz for a period is
  $(V_1 - V_0 - F)/(V_0 + \sum_k w_k F_k)$, where $w_k$ is the fraction of the period
  remaining after flow k.

### 4.12 Portfolio risk

* **Ledoit–Wolf shrinkage.** The estimator is $\hat\Sigma = \delta F + (1-\delta)S$, with the
  analytic optimal intensity. The target F is either the scaled identity (2004) or the
  constant-correlation matrix (2003).
* **Marchenko–Pastur denoising.** Correlation eigenvalues below
  $\lambda_+ = \sigma^2(1 + \sqrt{N/T})^2$ are replaced by their mean, which preserves the trace.
  The result is renormalised to a unit diagonal.
* **Allocation.**
  * Global minimum variance, solved analytically.
  * Long-only minimum variance by FISTA with exact simplex projection.
  * Equal risk contribution, where $w_i(\Sigma w)_i = \sigma_p^2/N$, by cyclical coordinate
    descent on Spinu's convex objective.
  * Hierarchical Risk Parity (López de Prado 2016). Single-linkage clustering on the distance of
    distances of $d_{ij} = \sqrt{(1-\rho_{ij})/2}$, quasi-diagonalisation, then recursive
    bisection with inverse-variance clusters.
* **VaR and expected shortfall.**
  * Historical simulation.
  * Gaussian.
  * Cornish–Fisher, with ES obtained by integrating the CF quantile.
  * Filtered historical simulation (Barone-Adesi et al. 1999), with GARCH or GJR refitted every
    k days.
  * Monte Carlo with Gaussian or multivariate Student-t paths, rescaled to match the covariance.
* **Backtests.**
  * Kupiec proportion of failures,
    $LR_{POF} = -2\ln\big[(1-p)^{n-x}p^x\big] + 2\ln\big[(1-\hat p)^{n-x}\hat p^{\,x}\big]$.
  * Christoffersen independence and conditional coverage likelihood-ratio tests.

---

## 5. Validation

Every reference value below is pinned in `tests/`. A regression in any estimator fails the
build.

| Component | Check | Reference | Result |
|---|---|---|---|
| Matching engine | 20,000 random operations against a brute-force matcher | Identical trades and depth | Exact |
| Hawkes EM, univariate | μ = 0.5, n = 0.5, β = 1.6, T = 30,000 s | Ground truth | μ̂ = 0.498, n̂ = 0.489, β̂ = 1.571 |
| Hawkes EM, bivariate | Cross-exciting process | Ground truth | Every branching entry within 0.05 |
| Hawkes stationarity | Empirical rates | (I − G)⁻¹μ | Within 5% |
| Micro-price | Symmetry and ordering | Theory | Antisymmetric, monotone, inside the half-spread |
| OFI | Hand-computed event sequence | Cont–Kukanov–Stoikov definition | Exact |
| Backtester | PnL recomputed from fills: cash + position × mid − fees | Accounting identity | 1e-6; identical across repeated runs |
| Almgren–Chriss | E and Var of the shortfall | 20,000-path Monte Carlo | 0.12% (mean) and 0.7% (sd) at λ = 10⁻⁶ |
| Black–Scholes Greeks | Delta, gamma, volga | Central finite differences | 1e-8, 1e-6, 1e-4 |
| Implied volatility | 1 day–10 years, K/F 0.3–3, σ 2%–400%, calls and puts | Round trip | < 1e-10 plus a conditioning term |
| Heston COS | Fang–Oosterlee benchmark | Published value and independent quadrature | 5×10⁻¹⁰ |
| Heston COS | 4 maturities × 7 strikes × call/put | Gil-Pelaez quadrature | < 1e-7 at N = 512 |
| Heston | Vol of vol → 0 | Black–Scholes | 1e-5 |
| Heston QE | Forward martingale; prices | COS | Within 3.5 s.e. |
| Sobol′ | 1,023 polynomials; stratification of 2¹⁰ points in 256 dimensions | Primitivity over GF(2) | All pass |
| American put | S = 36, K = 40 | Longstaff & Schwartz (2001), Table 1 | 4.4718 ± 0.0043 vs 4.472 |
| SABR, SVI | Calibration on exact quotes | Known parameters | 1e-4 or better |
| Dupire | w = aT + bT² | σ²_loc = a + 2bT | 1e-6 |
| Rough Bergomi | E[S_T], E[V_T], skew exponent | Martingale, ξ₀, H − ½ | Within MC error; < 5%; −0.45 to −0.47 vs −0.43 |
| ADF | Statistic, p-value, critical values | statsmodels `adfuller` | 1e-4, 1e-5, 1e-5 |
| Engle–Granger | Statistic, critical values | statsmodels `coint` | 1e-4, 1e-5 |
| Johansen | Eigenvalues, trace and max-eigen statistics | statsmodels `coint_johansen` | 1e-6, 1e-3 |
| OLS HC0 / Newey–West | Standard errors | statsmodels | 2e-4 |
| Variance ratio | VR, z, z* | arch `VarianceRatio` | 1e-4, 2e-3 |
| GARCH(1,1) | α, β, log-likelihood | arch `arch_model` | ±1e-3, ±0.5 |
| Ledoit–Wolf | Intensity and matrix | scikit-learn `LedoitWolf` | 1e-8 relative |
| Ledoit–Wolf, constant correlation | Matrix | Wolf's `covCor.m` | 1e-8 relative |
| HRP | Leaf order and weights | SciPy linkage + reference implementation | Exact order; 1e-6 |
| ERC / long-only min-variance | Weights | SciPy L-BFGS-B / SLSQP | 2e-6 / 2e-5 |
| Kupiec / Christoffersen | LR statistics, p-values | Closed form, SciPy χ² | 1e-10 / 1e-8 |
| Stat-arb strategies | Independent random walks | No edge | Pass |
| Gaussian HMM | Forward–backward probabilities and likelihood; Viterbi path | Brute-force enumeration of every state path, 20 cases | 1e-10; identical path |
| Gaussian HMM | Simulated two-state process, T = 5,000 | Ground truth | σ within 6%, a_ii within 0.02 |
| Gaussian HMM, one state | Fit | Closed-form Gaussian MLE | 1e-12 relative |
| CSCV (PBO) | Fast block-moment algorithm | Direct enumeration of every split | Same winners; logits 1e-12, Sharpe ratios 1e-9 |
| CSCV (PBO) | 50 settings of pure noise, 20 samples | ½ by symmetry | Mean within 0.08 of ½ |
| Trading rules | Signals and positions by hand; changing every price after day t leaves weights and returns up to t unchanged | Hand computation; causality | 1e-12 |
| XIRR | Worked example of the spreadsheet XIRR function | 37.3362535% | 1e-8 |
| Time-weighted return | Flows of varying size and timing under uniform price moves | Invariance | 1e-10 |
| Tax lots | Realised plus unrealised gain, shares and cash under FIFO, LIFO, HIFO and average cost | Invariance | 1e-6 relative |
| SHA-256 | FIPS 180-4 examples, including one million 'a' | Published digests | Exact |

---

## 6. Performance

Measured on a shared 4-vCPU cloud VM with GCC 13 `-O3`, single-threaded unless noted. Timings
vary by roughly 10–20% between runs.

| Operation | Latency / throughput | Source |
|---|---|---|
| Order book add / cancel / aggressive match | p50 143 / 251 / 169 ns, p99 411 / 631 / 583 ns | `bench_lob`, 3M operations, about 255k resting orders |
| Order book throughput, untimed loop | 13.0 M operations/s | `bench_lob` |
| SPSC ring, cross-thread | 55–110 M messages/s | `bench_lob` |
| Market simulator | 4.9 M events/s (160,000× real time) | `bench_lob` |
| Feed → strategy → gateway over two SPSC hops | tick-to-trade p50 ≈ 0.8 µs; strategy decision p50 48 ns | `qm_live_pipeline` |
| Black–Scholes price / 8 Greeks / implied vol | 42 ns / 57 ns / 0.43 µs | `bench_pricing` |
| Heston characteristic function | 94 ns | `bench_pricing` |
| Heston COS, N = 256: one strike / 50 strikes | 34 µs / 87 µs | `bench_pricing` |
| GBM Monte Carlo / Heston QE | 43 M paths/s / 27 M steps/s | `bench_pricing` |
| Sobol′, 64 dimensions | 12 M points/s | `bench_pricing` |
| GARCH(1,1) MLE with Hessian standard errors (n = 2,500) | 42 ms | `bench_risk` |
| GARCH filter + log-likelihood | 130 M observations/s | `bench_risk` |
| Latent-spread Kalman log-likelihood | 52 M steps/s | `bench_risk` |
| HRP / ERC, N = 200 | 6.2 ms / 0.55 ms | `bench_risk` |
| Monte Carlo VaR, 60 assets | 1.5 M paths/s | `bench_risk` |

---

## 7. Reproducing the results

Requirements: CMake ≥ 3.20 and a C++20 compiler (GCC ≥ 12 or Clang ≥ 15). There are no other
dependencies.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
```
```bash
cmake --build build
```
```bash
./build/qm_tests
```

Build options:

* `-DQM_NATIVE=ON` adds `-march=native`.
* `-DQM_SANITIZE=ON` builds with AddressSanitizer and UBSan.
* `-DQM_BUILD_TESTS=OFF`, `-DQM_BUILD_APPS=OFF` and `-DQM_BUILD_BENCH=OFF` skip targets.
* `./build/qm_tests <substring>` runs the matching test cases.

| Command | Reproduces | Runtime |
|---|---|---|
| `./build/qm_market_making 1 2024` | §3.1: calibration, single-session table, 8-session robustness, latency sweep | ~5 s |
| `./build/qm_microstructure 4 11` | §3.2 and §3.3: stylized facts, Hawkes MLE, signature plot, OFI impact, Almgren–Chriss | ~1 s |
| `./build/qm_pricing` | §3.4: Heston, variance reduction, American options, calibrations, rough Bergomi, arbitrage | ~6 s |
| `./build/qm_statarb` | §3.5: cointegration, Kalman pairs, Avellaneda–Lee | ~5 s |
| `./build/qm_risk` | §3.6: covariance estimation, allocation, VaR backtests, tail shape | ~4 s |
| `./build/qm_live_pipeline 2000000` | Threaded feed → strategy → gateway latency | < 1 s |
| `./build/bench_lob`, `./build/bench_pricing`, `./build/bench_risk` | §6 | ~2 s / ~5 s / ~10 s |
| `./build/qmarket_desk --check` | §2.1: every Desk service over loopback HTTP | < 1 s |
| `./build/qmarket_desk`, then the Pairs scanner, the Arena, the Strategy lab, Market regimes and Performance (Load example ledger) | §2.3 to §2.7 on the demo universe | interactive |

The first argument of `qm_market_making` and `qm_microstructure` is the session length in
hours, and the second is the seed.

---

## 8. Testing and continuous integration

* **Test suite.** The self-registering suite `qm_tests` has 314 test cases and about
  1,207,000 checks, and runs in about 16 s in Release.
* **Test types:**
  * unit tests;
  * randomized differential tests: the matching engine, bitset and hash map against
    brute-force references;
  * statistical tests: estimator recovery of known parameters, test size and power, KS
    goodness of fit;
  * pinned reference values from statsmodels, arch, scikit-learn and SciPy;
  * property tests: put–call parity, martingale conditions, antisymmetry, monotonicity and the
    accounting identities;
  * server tests over real loopback sockets: HTTP parsing edge cases and request smuggling
    shapes, WebSocket framing and close handshakes, the Host and Origin checks, limits and
    timeouts;
  * Desk service tests:
    * each endpoint's contract and validation;
    * recovery of planted effects: the cointegrated pair, the leverage-free volatility model,
      the strategy with a real edge, the two-regime process;
    * workspace persistence and handling of corrupt files;
    * ledger replay and its refusals;
    * Arena sessions replayed byte for byte, and take-overs that rejoin the original;
  * backup tests:
    * every corruption and unsafe entry refused;
    * pax and macOS archives accepted;
    * restores interrupted at each step and then resumed.
* **CI.** `.github/workflows/ci.yml` builds and tests three configurations with `-Werror`:
  GCC Release, Clang Release, and GCC with AddressSanitizer + UndefinedBehaviorSanitizer. The
  non-sanitizer jobs also run each research application as a smoke test, and every job runs
  `qmarket_desk --check`.

---

## 9. Repository layout

```
include/qm/
  core/      types.hpp rng.hpp object_pool.hpp spsc_ring.hpp latency.hpp sha256.hpp
  math/      special.hpp linalg.hpp optimize.hpp sobol.hpp
  stats/     descriptive.hpp regression.hpp unit_root.hpp mean_reversion.hpp garch.hpp
             kalman.hpp performance.hpp hmm.hpp overfitting.hpp
  lob/       order_book.hpp hier_bitset.hpp flat_id_map.hpp snapshot.hpp
  sim/       hawkes.hpp market_simulator.hpp
  signals/   microprice.hpp order_flow.hpp realized.hpp alpha.hpp
  strategy/  market_making.hpp makers.hpp almgren_chriss.hpp
  backtest/  backtester.hpp
  pricing/   black_scholes.hpp heston.hpp quadrature.hpp monte_carlo.hpp brownian_bridge.hpp
             american.hpp sabr.hpp rough_bergomi.hpp
  vol/       svi.hpp
  statarb/   synthetic.hpp backtest.hpp strategies.hpp rules.hpp
  risk/      covariance.hpp portfolio.hpp var.hpp
  net/       json.hpp http.hpp http_parser.hpp http_server.hpp websocket.hpp sha1.hpp base64.hpp
             assets.hpp
  app/       api.hpp workspace.hpp csv_import.hpp demo_data.hpp analytics.hpp (risk, optimiser,
             planner, pairs, regimes, strategy lab) ledger.hpp backup.hpp options_service.hpp
             execution_service.hpp arena*.hpp (engine, session, leaderboard, history), and
             shared helpers: selection, estimation, sampling, portfolio_math, dates,
             service_util
  test/      qm_test.hpp
src/         implementations, compiled into the static library libqmarket
tests/       test_*.cpp, one runner (qm_tests)
apps/        qm_market_making qm_microstructure qm_pricing qm_statarb qm_risk qm_live_pipeline
             qmarket_desk
bench/       bench_lob bench_pricing bench_risk
web/         index.html, css/, js/ (app shell, API client, SVG charts, command palette) and
             js/views/ (one per page)
cmake/       embed_assets.cmake: compiles web/ into the qmarket_desk executable
docs/        MICROSTRUCTURE.md PRICING.md STATARB_RISK.md DESK_PRD.md DESK_API.md images/
```

Further reading:

* [docs/MICROSTRUCTURE.md](docs/MICROSTRUCTURE.md): matching engine internals, Hawkes
  estimation, simulator design and the market-making study.
* [docs/PRICING.md](docs/PRICING.md): numerical methods for pricing and volatility surfaces.
* [docs/STATARB_RISK.md](docs/STATARB_RISK.md): econometrics, statistical arbitrage and
  portfolio risk.
* [docs/DESK_PRD.md](docs/DESK_PRD.md): product requirements for QMarket Desk.
* [docs/DESK_API.md](docs/DESK_API.md): the Desk's HTTP and WebSocket API.

**Implementation notes.**

* Prices and quantities are 64-bit integers (ticks and lots), so matching never compares
  floating-point values.
* The order book's hot path performs no allocation and no virtual dispatch.
* All randomness flows through explicitly seeded generators.
* Research and live code share the same feature computation, matching engine and strategy
  classes.

---

## 10. Limitations and extensions

* **One simulated venue.** The market-making results come from one simulated venue with a single
  asset and a stationary parameterisation. Real markets have intraday seasonality, regime
  changes, news and competing liquidity providers. A natural extension is a population of
  competing market makers with heterogeneous latency, which would make the latency result in
  §3.1 sharper.
* **Simple latency model.** Latency is a fixed delay, with no jitter, exchange-side queueing or
  matching-engine throttling. Queue position is exact, but the race to the queue is not modelled.
* **Linear alpha.** The forecast is linear in three features and fit in-sample on a single
  2-hour session. Richer models fall outside this study, such as deep OFI (Kolm, Turiel &
  Westray 2023) or a state-dependent Hawkes process. So does an optimal-control formulation
  that treats the signal as a state variable (Cartea, Donnelly & Jaimungal 2018).
* **Synthetic data.** Stat-arb and risk studies use synthetic data with known ground truth, which
  allows exact scoring of estimators. Applying them to market data needs a data adapter, which
  is not part of the library.
* **Desk data.** The Desk works on end-of-day prices that the user imports, and on its
  synthetic demo universe. It has no broker or market-data connection, by design, because it
  makes no network requests. Its risk and planning results inherit the usual limits of
  historical estimation: a short or unrepresentative history gives confident-looking but
  fragile numbers, which is why every model is backtested and every Sharpe ratio is shown with
  its interval.
* **Sharpe ratios.** Market-making Sharpe ratios are reported per session and not annualised, for
  the reasons in §3.1.
* **Overfitting statistics.** The deflated Sharpe ratio treats the spread of Sharpe ratios
  across settings as noise, so it over-deflates grids whose settings differ systematically,
  for example by cost drag (§2.5). CSCV's halves partition one sample, so its degradation slope
  has a built-in pull towards −1. Neither statistic accounts for rules tried outside the grid.
* **Regimes.** Emissions are Gaussian within each state, and the transition matrix is constant,
  so regime changes cannot depend on observed variables such as volatility or spreads. A
  Student-t emission or a time-varying transition model would address each limit. The
  persistence rule (a_ii ≥ ½) is a judgement, not a test.
* **Ledger.** One currency and no corporate actions: splits and spin-offs must be entered as
  trades. The long-term threshold is one year, and the Desk applies no wash-sale or other
  jurisdiction-specific tax rule. It reports gains; it gives no tax advice.

---

## 11. References

**Market microstructure and order flow**
* Bacry, E., Mastromatteo, I. & Muzy, J.-F. (2015). Hawkes processes in finance. *Market Microstructure and Liquidity* 1(1).
* Barndorff-Nielsen, O. & Shephard, N. (2004). Power and bipower variation with stochastic volatility and jumps. *Journal of Financial Econometrics* 2(1).
* Bouchaud, J.-P., Mézard, M. & Potters, M. (2002). Statistical properties of stock order books: empirical results and models. *Quantitative Finance* 2(4).
* Brown, E., Barbieri, R., Ventura, V., Kass, R. & Frank, L. (2002). The time-rescaling theorem and its application to neural spike train data analysis. *Neural Computation* 14(2).
* Cont, R., Kukanov, A. & Stoikov, S. (2014). The price impact of order book events. *Journal of Financial Econometrics* 12(1).
* Easley, D., López de Prado, M. & O'Hara, M. (2012). Flow toxicity and liquidity in a high-frequency world. *Review of Financial Studies* 25(5).
* Glosten, L. & Milgrom, P. (1985). Bid, ask and transaction prices in a specialist market with heterogeneously informed traders. *Journal of Financial Economics* 14(1).
* Kyle, A. (1985). Continuous auctions and insider trading. *Econometrica* 53(6).
* Large, J. (2007). Measuring the resiliency of an electronic limit order book. *Journal of Financial Markets* 10(1).
* Lewis, E. & Mohler, G. (2011). A nonparametric EM algorithm for multiscale Hawkes processes. *Journal of Nonparametric Statistics*.
* Ogata, Y. (1981). On Lewis' simulation method for point processes. *IEEE Transactions on Information Theory* 27(1).
* Ozaki, T. (1979). Maximum likelihood estimation of Hawkes' self-exciting point processes. *Annals of the Institute of Statistical Mathematics* 31.
* Roll, R. (1984). A simple implicit measure of the effective bid-ask spread in an efficient market. *Journal of Finance* 39(4).
* Smith, E., Farmer, J. D., Gillemot, L. & Krishnamurthy, S. (2003). Statistical theory of the continuous double auction. *Quantitative Finance* 3(6).
* Stoikov, S. (2018). The micro-price: a high-frequency estimator of future prices. *Quantitative Finance* 18(12).
* Veen, A. & Schoenberg, F. (2008). Estimation of space-time branching process models in seismology using an EM-type algorithm. *JASA* 103(482).
* Xu, K., Gould, M. & Howison, S. (2019). Multi-level order-flow imbalance in a limit order book. *Market Microstructure and Liquidity* 4.
* Zhang, L., Mykland, P. & Aït-Sahalia, Y. (2005). A tale of two time scales. *JASA* 100(472).
* Zovko, I. & Farmer, J. D. (2002). The power of patience: a behavioural regularity in limit-order placement. *Quantitative Finance* 2(5).

**Market making and execution**
* Almgren, R. & Chriss, N. (2000). Optimal execution of portfolio transactions. *Journal of Risk* 3(2).
* Avellaneda, M. & Stoikov, S. (2008). High-frequency trading in a limit order book. *Quantitative Finance* 8(3).
* Cartea, Á., Donnelly, R. & Jaimungal, S. (2018). Enhancing trading strategies with order book signals. *Applied Mathematical Finance* 25(1).
* Guéant, O., Lehalle, C.-A. & Fernandez-Tapia, J. (2013). Dealing with the inventory risk: a solution to the market making problem. *Mathematics and Financial Economics* 7(4).
* Kolm, P., Turiel, J. & Westray, N. (2023). Deep order flow imbalance: extracting alpha at multiple horizons from the limit order book. *Mathematical Finance* 33(4).

**Derivatives and volatility**
* Albrecher, H., Mayer, P., Schoutens, W. & Tistaert, J. (2007). The little Heston trap. *Wilmott Magazine*.
* Andersen, L. (2008). Simple and efficient simulation of the Heston stochastic volatility model. *Journal of Computational Finance* 11(3).
* Bayer, C., Friz, P. & Gatheral, J. (2016). Pricing under rough volatility. *Quantitative Finance* 16(6).
* Bennedsen, M., Lunde, A. & Pakkanen, M. S. (2017). Hybrid scheme for Brownian semistationary processes. *Finance and Stochastics* 21(4).
* Fang, F. & Oosterlee, C. W. (2008). A novel pricing method for European options based on Fourier-cosine series expansions. *SIAM Journal on Scientific Computing* 31(2).
* Gatheral, J. (2006). *The Volatility Surface: A Practitioner's Guide*. Wiley.
* Gatheral, J. & Jacquier, A. (2014). Arbitrage-free SVI volatility surfaces. *Quantitative Finance* 14(1).
* Hagan, P., Kumar, D., Lesniewski, A. & Woodward, D. (2002). Managing smile risk. *Wilmott Magazine*.
* Heston, S. (1993). A closed-form solution for options with stochastic volatility. *Review of Financial Studies* 6(2).
* Joe, S. & Kuo, F. Y. (2008). Constructing Sobol sequences with better two-dimensional projections. *SIAM Journal on Scientific Computing* 30(5).
* Kemna, A. & Vorst, A. (1990). A pricing method for options based on average asset values. *Journal of Banking & Finance* 14(1).
* Leisen, D. & Reimer, M. (1996). Binomial models for option valuation: examining and improving convergence. *Applied Mathematical Finance* 3(4).
* Longstaff, F. & Schwartz, E. (2001). Valuing American options by simulation: a simple least-squares approach. *Review of Financial Studies* 14(1).
* Obloj, J. (2008). Fine-tune your smile: correction to Hagan et al. *Wilmott Magazine*.

**Econometrics, statistical arbitrage and risk**
* Avellaneda, M. & Lee, J.-H. (2010). Statistical arbitrage in the US equities market. *Quantitative Finance* 10(7).
* Bailey, D. H. & López de Prado, M. (2012). The Sharpe ratio efficient frontier. *Journal of Risk* 15(2).
* Bailey, D. H. & López de Prado, M. (2014). The deflated Sharpe ratio. *Journal of Portfolio Management* 40(5).
* Barone-Adesi, G., Giannopoulos, K. & Vosper, L. (1999). VaR without correlations for portfolios of derivative securities. *Journal of Futures Markets* 19(5).
* Christoffersen, P. (1998). Evaluating interval forecasts. *International Economic Review* 39(4).
* Clegg, M. & Krauss, C. (2018). Pairs trading with partial cointegration. *Quantitative Finance* 18(1).
* Engle, R. F. & Granger, C. W. J. (1987). Co-integration and error correction. *Econometrica* 55(2).
* Glosten, L., Jagannathan, R. & Runkle, D. (1993). On the relation between the expected value and the volatility of the nominal excess return on stocks. *Journal of Finance* 48(5).
* Johansen, S. (1991). Estimation and hypothesis testing of cointegration vectors in Gaussian vector autoregressive models. *Econometrica* 59(6).
* Kupiec, P. (1995). Techniques for verifying the accuracy of risk measurement models. *Journal of Derivatives* 3(2).
* Ledoit, O. & Wolf, M. (2003). Honey, I shrunk the sample covariance matrix. *Journal of Portfolio Management* 30(4).
* Ledoit, O. & Wolf, M. (2004). A well-conditioned estimator for large-dimensional covariance matrices. *Journal of Multivariate Analysis* 88(2).
* Lo, A. W. & MacKinlay, A. C. (1988). Stock market prices do not follow random walks. *Review of Financial Studies* 1(1).
* López de Prado, M. (2016). Building diversified portfolios that outperform out of sample. *Journal of Portfolio Management* 42(4).
* MacKinnon, J. G. (1994). Approximate asymptotic distribution functions for unit-root and cointegration tests. *Journal of Business & Economic Statistics* 12(2).
* MacKinnon, J. G. (2010). Critical values for cointegration tests. Queen's Economics Department Working Paper 1227.
* Newey, W. K. & West, K. D. (1987). A simple, positive semi-definite, heteroskedasticity and autocorrelation consistent covariance matrix. *Econometrica* 55(3).
* Politis, D. N. & Romano, J. P. (1994). The stationary bootstrap. *JASA* 89(428).
* Spinu, F. (2013). An algorithm for computing risk parity weights. SSRN 2297383.

**Backtest overfitting, trading rules and regimes**
* Bailey, D. H., Borwein, J., López de Prado, M. & Zhu, Q. J. (2017). The probability of backtest overfitting. *Journal of Computational Finance* 20(4).
* Baum, L. E., Petrie, T., Soules, G. & Weiss, N. (1970). A maximization technique occurring in the statistical analysis of probabilistic functions of Markov chains. *Annals of Mathematical Statistics* 41(1).
* Biernacki, C., Celeux, G. & Govaert, G. (2003). Choosing starting values for the EM algorithm for getting the highest likelihood in multivariate Gaussian mixture models. *Computational Statistics & Data Analysis* 41(3–4).
* Brock, W., Lakonishok, J. & LeBaron, B. (1992). Simple technical trading rules and the stochastic properties of stock returns. *Journal of Finance* 47(5).
* Hamilton, J. D. (1989). A new approach to the economic analysis of nonstationary time series and the business cycle. *Econometrica* 57(2).
* Jegadeesh, N. & Titman, S. (1993). Returns to buying winners and selling losers: implications for stock market efficiency. *Journal of Finance* 48(1).
* Lehmann, B. N. (1990). Fads, martingales, and market efficiency. *Quarterly Journal of Economics* 105(1).
* Lo, A. W. & MacKinlay, A. C. (1990). When are contrarian profits due to stock market overreaction? *Review of Financial Studies* 3(2).
* Moreira, A. & Muir, T. (2017). Volatility-managed portfolios. *Journal of Finance* 72(4).
* Moskowitz, T. J., Ooi, Y. H. & Pedersen, L. H. (2012). Time series momentum. *Journal of Financial Economics* 104(2).
* Rabiner, L. R. (1989). A tutorial on hidden Markov models and selected applications in speech recognition. *Proceedings of the IEEE* 77(2).
* Schwarz, G. (1978). Estimating the dimension of a model. *Annals of Statistics* 6(2).
* Viterbi, A. J. (1967). Error bounds for convolutional codes and an asymptotically optimum decoding algorithm. *IEEE Transactions on Information Theory* 13(2).

**Performance measurement and data integrity**
* Bacon, C. R. (2008). *Practical Portfolio Performance Measurement and Attribution*, 2nd ed. Wiley.
* Brent, R. P. (1973). *Algorithms for Minimization without Derivatives*. Prentice-Hall.
* CFA Institute (2019). *Global Investment Performance Standards (GIPS) for Firms*, 2020 edition.
* Dietz, P. O. (1968). Components of a measurement model: rate of return, risk, and timing. *Journal of Finance* 23(2).
* IEEE (2017). *IEEE Std 1003.1-2017 (POSIX)*, `pax` utility: the ustar and pax interchange formats.
* NIST (2015). *FIPS PUB 180-4: Secure Hash Standard*.

Full per-module reference lists are in the three documents under `docs/`.
